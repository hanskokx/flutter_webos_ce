/* Cut from Lunacy's gl_server.c (Apache 2.0): replays the GL calls a program streams. */
#define GLES_VERSION 2
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pvrtc.h"
#include "gl_protocol.h"
#include "gl_sizes.h"
#define GL_FRAMEBUFFER_OES GL_FRAMEBUFFER
#define GL_RENDERBUFFER_OES GL_RENDERBUFFER
#define REPLAY_INC "gles2_replay.inc"
#define GLES_NAMES
#include REPLAY_INC
#undef GLES_NAMES
#define LOGI(...) (printf(__VA_ARGS__), putchar('\n'))
#define LOGW LOGI
struct ctx { int errors, dump, check_all, frames; };
static __thread struct ctx *cur;
static void app_swap(struct ctx *c);
static void missing(const char *name) { LOGW("pdk gl: the device's GLES %d has no %s; skipped", GLES_VERSION, name); }

/* Grows *buf to at least need bytes. On failure the buffer and its capacity stay as they were
   and 0 comes back: the caller skips what it was about to write, rather than writing past it. */
static int grow(void *buf, size_t *cap, size_t need)
{
	if (need <= *cap) return 1;
	void *n = realloc(*(void **)buf, need);
	if (!n) { LOGW("pdk gl: out of memory for %zu bytes", need); return 0; }
	*(void **)buf = n; *cap = need;
	return 1;
}

/* ---- the reader ---- */
struct reader { const uint8_t *p, *end; };
/* A length the app sent, and the same padded to 4 as the client pads, if both fit in what is
   left of the batch. Tested before padding: a length near 2^32 would wrap to a small one. */
static int fits(const struct reader *r, uint32_t len, size_t *padded)
{
	size_t left = (size_t)(r->end - r->p), pad = ((size_t)len + 3) & ~(size_t)3;
	if ((size_t)len > left || pad > left) return 0;
	*padded = pad;
	return 1;
}
static uint32_t get_u32(struct reader *r) { uint32_t v = 0; if (r->p + 4 <= r->end) { memcpy(&v, r->p, 4); r->p += 4; } return v; }
static float get_f32(struct reader *r) { float v = 0; if (r->p + 4 <= r->end) { memcpy(&v, r->p, 4); r->p += 4; } return v; }
/* A copied pointer argument: [u32 len][bytes]; NULL when the app passed NULL. */
static __thread uint32_t blob_len;   /* the last blob's length, for the checks before an upload */
static const void *get_blob(struct reader *r, uint32_t present)
{
	uint32_t len = get_u32(r);
	size_t padded;   /* the client pads blobs to 4 */
	blob_len = len;
	const void *p = r->p;
	if (!fits(r, len, &padded)) { blob_len = 0; r->p = r->end; return NULL; }
	r->p += padded;
	return present ? p : NULL;
}

/* ---- arrays: the app's client-side arrays arrive with each draw ---- */
static __thread uint8_t *index_scratch; static __thread size_t index_cap;   /* a draw's indices, when in the app's memory */
static __thread GLuint element_bound, array_bound;
static __thread int client_unit;
#define ARRAYS 10
struct array { int enabled; GLint size; GLenum type; GLsizei stride; uint32_t offset; uint8_t *data; size_t cap; int fresh; GLboolean normalized;
	uint32_t first;  /* GLES 1.1: the element the copy starts at (the draw's lowest) */
	GLuint buffer;   /* the buffer object the pointer was set with, 0 for an array in the app's memory */ };
#if GLES_VERSION == 2
#undef ARRAYS
#define ARRAYS 16   /* vertex attributes */
#endif
static __thread struct array arrays[ARRAYS];

/* An ARRAY command (GLES 1.1: slot, size, stride, type, first element, 0) or ATTRIB command (GLES 2:
   index, size, type, normalized, stride), then the bytes; slot 255 is a draw's indices. */
static void take_array(struct reader *r, int attrib)
{
	uint32_t s = get_u32(r), size, stride, type, normalized = 0, first = 0;
	if (attrib) { size = get_u32(r); type = get_u32(r); normalized = get_u32(r); stride = get_u32(r); first = get_u32(r); }
	else { size = get_u32(r); stride = get_u32(r); type = get_u32(r); first = get_u32(r); get_u32(r); }
	uint32_t len = get_u32(r);
	size_t padded;
	if (!fits(r, len, &padded)) { r->p = r->end; return; }
	if (s == 255) {
		if (grow(&index_scratch, &index_cap, len)) memcpy(index_scratch, r->p, len);
	} else if (s < ARRAYS) {
		struct array *a = &arrays[s];
		if (!grow(&a->data, &a->cap, len)) { r->p += padded; return; }
		memcpy(a->data, r->p, len);
		a->size = (GLint)size; a->stride = (GLsizei)stride; a->type = type; a->normalized = (GLboolean)normalized; a->fresh = 1; a->buffer = 0; a->first = first;
	}
	r->p += padded;
}

/* Where element 0 would be: the copy starts at the draw's lowest element, which GL then
   reads at its own index (it reads nothing below it). */
static const void *array_base(const struct array *a)
{
	size_t stride = a->stride > 0 ? (size_t)a->stride : (size_t)(a->size ? a->size : 1) * gl_type_size(a->type);
	return (const uint8_t *)a->data - (size_t)a->first * stride;
}

#if GLES_VERSION == 2
/* Before a draw: each attribute whose elements just arrived points at the copy. */
static void apply_attribs(void)
{
	for (GLuint i = 0; i < ARRAYS; i++) {
		struct array *a = &arrays[i];
		if (!a->fresh) continue;
		a->fresh = 0;
		if (array_bound) glBindBuffer(GL_ARRAY_BUFFER, 0);
		glVertexAttribPointer(i, a->size, a->type, a->normalized, a->stride, array_base(a));
		if (array_bound) glBindBuffer(GL_ARRAY_BUFFER, array_bound);
	}
}
#else
static void remember_pointer(int id, int unit, GLint size, GLenum type, GLsizei stride, uint32_t offset)
{
	int s = id == 3 ? 3 + unit : (id < 3 ? id : id + 3);
	struct array *a = &arrays[s];
	a->size = size; a->type = type; a->stride = stride; a->offset = offset; a->buffer = array_bound;
	/* With a VBO bound the offset is the pointer: set it now, as the app did. */
	if (array_bound) {
		const GLvoid *p = (const GLvoid *)(uintptr_t)offset;
		switch (s) {
		case 0: glVertexPointer(size, type, stride, p); break;
		case 1: glColorPointer(size, type, stride, p); break;
		case 2: glNormalPointer(type, stride, p); break;
		case 3: case 4: case 5: case 6: glClientActiveTexture(GL_TEXTURE0 + (s - 3)); glTexCoordPointer(size, type, stride, p); glClientActiveTexture(GL_TEXTURE0 + client_unit); break;
		case 7: glPointSizePointerOES(type, stride, p); break;
		default: break;
		}
	}
}
static void server_enable(GLenum cap, int on)
{
	int s = -1;
	switch (cap) {
	case GL_VERTEX_ARRAY: s = 0; break; case GL_COLOR_ARRAY: s = 1; break; case GL_NORMAL_ARRAY: s = 2; break;
	case GL_TEXTURE_COORD_ARRAY: s = 3 + client_unit; break; case GL_POINT_SIZE_ARRAY_OES: s = 7; break;
	default: break;
	}
	if (s >= 0) arrays[s].enabled = on;
	if (on) glEnableClientState(cap); else glDisableClientState(cap);
}
/* Before a draw: point the real GL at the copies that just arrived. */
static void apply_arrays(void)
{
	for (int s = 0; s < ARRAYS; s++) {
		struct array *a = &arrays[s];
		if (!a->fresh) continue;
		a->fresh = 0;
		const void *p = array_base(a);
		switch (s) {
		case 0: glVertexPointer(a->size, a->type, a->stride, p); break;
		case 1: glColorPointer(a->size, a->type, a->stride, p); break;
		case 2: glNormalPointer(a->type, a->stride, p); break;
		case 3: case 4: case 5: case 6:
			glClientActiveTexture(GL_TEXTURE0 + (s - 3)); glTexCoordPointer(a->size, a->type, a->stride, p);
			glClientActiveTexture(GL_TEXTURE0 + client_unit); break;
		case 7: glPointSizePointerOES(a->type, a->stride, p); break;
		default: break;
		}
	}
}
#endif

/* ---- uploads ---- */
static __thread GLint unpack_alignment = 4;
static int has_bgra = -1;
static size_t upload_bytes(GLsizei w, GLsizei h, GLenum format, GLenum type)
{
	return gl_image_bytes(w, h, format, type, unpack_alignment);
}
/*
 * Before glTexImage2D / glTexSubImage2D: the driver reads as many bytes as the size says,
 * so an upload shorter than that is skipped rather than read past (logged once). BGRA
 * (GL_EXT_texture_format_BGRA8888, which the TouchPad's GPU had) is swizzled to RGBA on a
 * device whose GLES 1.1 hasn't it. Returns the pixels to use, or NULL to skip.
 */
static __thread uint8_t *swizzled; static __thread size_t swizzled_cap;
static const void *upload(const char *name, GLsizei w, GLsizei h, GLint *internalformat, GLenum *format, GLenum type, const void *pixels)
{
	if (!pixels) return NULL;
	size_t need = upload_bytes(w, h, *format, type);
	if (blob_len < need) {
		static int told;
		if (told++ < 5) LOGW("pdk gl: %s %d x %d format 0x%x type 0x%x needs %zu bytes, got %u; skipped", name, w, h, *format, type, need, blob_len);
		return (const void *)-1;
	}
	if (*format != 0x80E1) return pixels;
	if (has_bgra < 0) { const char *e = (const char *)glGetString(GL_EXTENSIONS); has_bgra = e && strstr(e, "GL_EXT_texture_format_BGRA8888") != NULL; }
	if (has_bgra) return pixels;
	if (!grow(&swizzled, &swizzled_cap, need)) return (const void *)-1;
	const uint8_t *s = pixels;
	for (size_t i = 0; i + 3 < need; i += 4) { swizzled[i] = s[i + 2]; swizzled[i + 1] = s[i + 1]; swizzled[i + 2] = s[i]; swizzled[i + 3] = s[i + 3]; }
	*format = GL_RGBA; if (internalformat && *internalformat == 0x80E1) *internalformat = GL_RGBA;
	return swizzled;
}
/*
 * Before glCompressedTexImage2D / glCompressedTexSubImage2D: PVRTC (the TouchPad's own
 * compression, which PDK games ship their textures in) is decoded to RGBA8 and uploaded as
 * that where the driver hasn't GL_IMG_texture_compression_pvrtc (pvrtc.h). Returns 1 when
 * the call was handled here.
 */
static int has_pvrtc = -1;
static int compressed_upload(int sub, GLenum target, GLint level, GLint xoff, GLint yoff, GLenum format, GLsizei w, GLsizei h, const void *data)
{
	if (!data || !pvrtc_is_format(format)) return 0;
	if (has_pvrtc < 0) { const char *e = (const char *)glGetString(GL_EXTENSIONS); has_pvrtc = e && strstr(e, "GL_IMG_texture_compression_pvrtc") != NULL; }
	if (has_pvrtc) return 0;
	uint8_t *rgba = pvrtc_decode(data, blob_len, w, h, format == PVRTC_RGB_2BPP || format == PVRTC_RGBA_2BPP, format >= PVRTC_RGBA_4BPP);
	if (!rgba) {
		static int told;
		if (told++ < 5) LOGW("pdk gl: PVRTC 0x%x %d x %d in %u bytes not decoded; skipped", format, w, h, blob_len);
		return 1;
	}
	GLint align = 4; glGetIntegerv(GL_UNPACK_ALIGNMENT, &align); glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	if (sub) glTexSubImage2D(target, level, xoff, yoff, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	else glTexImage2D(target, level, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	glPixelStorei(GL_UNPACK_ALIGNMENT, align);
	free(rgba);
	return 1;
}

/* ---- the app's framebuffer and the card ---- */
/* The colour texture's name is one the app can't reach (the client generates from 0x30000000
   and 0x40000000, client_transport.h, and apps number their own from 1); textures may be named
   without glGenTextures. Framebuffers
   and renderbuffers may not, on Adreno at least: those are generated, and mapped below. */
#define APP_TEX   0x7FFFFF02u

/* The framebuffer entry points: GLES 1.1's extension, fetched by name, or GLES 2's core. */
static void (*bind_fb)(GLenum, GLuint);
static void (*fb_texture)(GLenum, GLenum, GLenum, GLuint, GLint);
static void (*bind_rb)(GLenum, GLuint);
static void (*rb_storage)(GLenum, GLenum, GLsizei, GLsizei);
static void (*fb_renderbuffer)(GLenum, GLenum, GLenum, GLuint);
static GLenum (*fb_status)(GLenum);
static void (*gen_fb)(GLsizei, GLuint *);
static void (*gen_rb)(GLsizei, GLuint *);
static __thread GLuint app_fb, app_depth;   /* the app's framebuffer 0, and its depth buffer */
/* The framebuffer the app has bound, by its real name, as the replay binds it: the blit puts
   it back (a query can't say: Tegra 3's GLES 1 refuses GL_FRAMEBUFFER_BINDING_OES). Where's
   My Water renders into a framebuffer of its own and leaves it bound across the swap. */
static __thread GLuint fb_bound;

/* The app's names to the driver's: framebuffers and renderbuffers (made when first bound),
   and GLES 2's shaders and programs (made when the app creates one, add_name). */
enum { RB_NAMES, FB_NAMES, PROG_NAMES };
struct names { GLuint *app, *real; int n, cap; int fb; };
static __thread struct names fb_names = { .fb = FB_NAMES }, rb_names = { .fb = RB_NAMES }, prog_names = { .fb = PROG_NAMES };
static void add_name(struct names *t, GLuint name, GLuint real);
static GLuint map_name(struct names *t, GLuint name, int make)
{
	if (!name) return t->fb == FB_NAMES ? app_fb : 0;
	for (int i = 0; i < t->n; i++) if (t->app[i] == name) return t->real[i];
	if (!make || t->fb == PROG_NAMES) return 0;
	GLuint real = 0;
	if (t->fb == FB_NAMES) { if (gen_fb) gen_fb(1, &real); } else { if (gen_rb) gen_rb(1, &real); }
	if (!real) return 0;
	add_name(t, name, real);
	return real;
}
static void add_name(struct names *t, GLuint name, GLuint real)
{
	if (t->n == t->cap) {
		size_t want = t->cap ? t->cap * 2 : 16, app_cap = t->cap * sizeof *t->app, real_cap = t->cap * sizeof *t->real;
		if (!grow(&t->app, &app_cap, want * sizeof *t->app) || !grow(&t->real, &real_cap, want * sizeof *t->real)) return;
		t->cap = want;
	}
	t->app[t->n] = name; t->real[t->n] = real; t->n++;
}
static void forget_name(struct names *t, GLuint real)
{
	for (int i = 0; i < t->n; i++) if (t->real[i] == real) { t->app[i] = t->app[t->n - 1]; t->real[i] = t->real[t->n - 1]; t->n--; return; }
}
static void delete_names(struct names *t, GLsizei n, const GLuint *names, void (*del)(GLsizei, const GLuint *))
{
	for (GLsizei k = 0; names && k < n; k++) {
		for (int i = 0; i < t->n; i++) if (t->app[i] == names[k]) {
			GLuint real = t->real[i];
			if (real != app_fb && del) del(1, &real);
			/* Deleting the bound framebuffer binds 0, which for the app is its own screen. */
			if (t == &fb_names && real == fb_bound) { fb_bound = app_fb; if (bind_fb) bind_fb(GL_FRAMEBUFFER_OES, app_fb); }
			t->app[i] = t->app[t->n - 1]; t->real[i] = t->real[t->n - 1]; t->n--;
			break;
		}
	}
}

static __thread uint8_t *replies; static __thread size_t replies_len, replies_cap;
static void reply(uint32_t type, const void *payload, uint32_t len)
{
	if (!grow(&replies, &replies_cap, (replies_len + 12 + (size_t)len) * 2)) return;
	uint32_t h[3] = { type, 0, len };
	memcpy(replies + replies_len, h, 12); replies_len += 12;
	if (len) { memcpy(replies + replies_len, payload, len); replies_len += len; }
}

#if GLES_VERSION == 2
/* ---- GLES 2's queries: the answer is [u32 return value], then [u32 length][bytes] per output ---- */
static __thread size_t answer_at;   /* where the answer's header is in the replies */
static void answer_begin(uint32_t ret)
{
	answer_at = replies_len;
	reply(LPDK_GL_RESULT, &ret, 4);
}
static void answer_add(const void *p, uint32_t n)
{
	uint32_t padded = (n + 3) & ~3u, len;
	if (!grow(&replies, &replies_cap, (replies_len + 4 + (size_t)padded) * 2)) return;
	memcpy(replies + replies_len, &n, 4); replies_len += 4;
	if (n) { if (p) memcpy(replies + replies_len, p, n); else memset(replies + replies_len, 0, n); memset(replies + replies_len + n, 0, padded - n); replies_len += padded; }
	len = (uint32_t)(replies_len - answer_at - 12);
	memcpy(replies + answer_at + 8, &len, 4);
}
/* A string output's buffer, the size the app gave. */
static __thread char *out_str; static __thread size_t out_cap;
static char *out_buffer(GLsizei n)
{
	if (n <= 0) return NULL;
	if (!grow(&out_str, &out_cap, (size_t)n)) return NULL;
	memset(out_str, 0, (size_t)n);
	return out_str;
}
/* A shader's source as the TouchPad's driver read it. GLSL ES allows nothing but a comment
   after `#else` or `#endif`; Adreno 220's preprocessor ignored what followed, as C
   preprocessors do, and today's drivers refuse the shader. Gameloft's Glitch engine ships
   `#endif]` (Asphalt 6: every race shader failed on a Galaxy Z Fold3, then the game crashed,
   2026-11-12). The stray tokens are blanked, up to a comment or the line's end; a valid
   shader comes through unchanged. */
static __thread char *src_copy; static __thread size_t src_cap;
static const char *shader_source(const char *src, GLint *n)
{
	if (!grow(&src_copy, &src_cap, (size_t)*n + 1)) return src;
	memcpy(src_copy, src, (size_t)*n); src_copy[*n] = 0;
	int fixed = 0;
	for (char *line = src_copy; *line; ) {
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '#') {
			p++;
			while (*p == ' ' || *p == '\t') p++;
			size_t k = !strncmp(p, "endif", 5) ? 5 : !strncmp(p, "else", 4) ? 4 : 0;
			if (k && (p[k] == ' ' || p[k] == '\t' || (p[k] && p[k] != '\n' && p[k] != '\r' && p[k] != '/'))) {
				for (p += k; *p && *p != '\n' && *p != '\r'; p++) {
					if (p[0] == '/' && (p[1] == '/' || p[1] == '*')) break;
					if (*p != ' ' && *p != '\t') { *p = ' '; fixed = 1; }
				}
			}
		}
		char *nl = strchr(line, '\n');
		if (!nl) break;
		line = nl + 1;
	}
	static int told;
	if (fixed && !told) { told = 1; LOGI("pdk gl: stray tokens after #else/#endif blanked in a shader (logged once)"); }
	/* Adreno 220 takes a default precision for float and int only ("Default Precision
	   Qualifier: invalid type"), though GLSL ES 1.00 (4.5.3) allows one for samplers too.
	   Skia, and so Flutter, opens every fragment shader with `precision mediump sampler2D;`,
	   and on a TouchPad every one failed: the app ran, and drew black (2026-12-28). The
	   statement is blanked; samplers already default to lowp, which the driver runs at the
	   same precision. */
	int samplers = 0;
	for (char *p = src_copy; (p = strstr(p, "precision")); ) {
		char *q = p + 9;
		if (p > src_copy && (p[-1] == '_' || (p[-1] | 32) - 'a' < 26u || p[-1] - '0' < 10u)) { p = q; continue; }
		while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
		size_t k = !strncmp(q, "lowp", 4) ? 4 : !strncmp(q, "mediump", 7) ? 7 : !strncmp(q, "highp", 5) ? 5 : 0;
		if (!k || (q[k] != ' ' && q[k] != '\t' && q[k] != '\n' && q[k] != '\r')) { p = q; continue; }
		for (q += k; *q == ' ' || *q == '\t' || *q == '\n' || *q == '\r'; q++) {}
		if (strncmp(q, "sampler", 7)) { p = q; continue; }
		for (q += 7; *q == '_' || (*q | 32) - 'a' < 26u || *q - '0' < 10u; q++) {}
		while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') q++;
		if (*q != ';') { p = q; continue; }
		for (; p <= q; p++) if (*p != '\n' && *p != '\r') *p = ' ';
		samplers = 1;
	}
	static int told_samplers;
	if (samplers && !told_samplers) { told_samplers = 1; LOGI("pdk gl: default precisions for samplers blanked in a shader (logged once)"); }
	return src_copy;
}

/* A shader that doesn't compile, or a program that doesn't link, is logged with the
   driver's message: GLSL the TouchPad's driver took and this one doesn't shows up here. */
static void check_compile(GLuint shader)
{
	GLint ok = 1; glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (ok) return;
	char log[512] = "", src[600] = ""; GLsizei n = 0;
	glGetShaderInfoLog(shader, sizeof log, NULL, log);
	glGetShaderSource(shader, sizeof src, &n, src);
	for (char *p = src; *p; p++) if (*p == '\n') *p = ' ';
	LOGW("pdk gl: a shader didn't compile: %s; source: %.400s", log, src);
}
static __thread int trace_programs;   /* files/pdk/glerrors: programs' lives logged too */

/* The app's name for a driver's object, for a query that answers with one. The app's names
   for programs, shaders, framebuffers and renderbuffers aren't the driver's (map_name), and a
   name read back is used again: apkenv saves GL_CURRENT_PROGRAM around its present and
   puts it back, and Unity's Temple Run 2, handed the driver's name, was put back on another
   program, then on a shader (glUseProgram -> 0x502 every frame), and drew flat grey
   (a Galaxy Z Fold3 and a Nexus 5, 2026-10-16). */
static GLuint app_name(struct names *t, GLuint real)
{
	if (t->fb == FB_NAMES && real == app_fb) return 0;
	for (int i = 0; i < t->n; i++) if (t->real[i] == real) return t->app[i];
	return real;
}
static struct names *names_for(GLenum pname)
{
	switch (pname) {
	case GL_CURRENT_PROGRAM: return &prog_names;
	case GL_FRAMEBUFFER_BINDING: return &fb_names;
	case GL_RENDERBUFFER_BINDING: return &rb_names;
	default: return NULL;
	}
}
static void unmap_integers(GLenum pname, GLint *v)
{
	struct names *t = names_for(pname);
	if (t && (*v || t == &fb_names)) *v = (GLint)app_name(t, (GLuint)*v);
}
static void unmap_floats(GLenum pname, GLfloat *v)
{
	struct names *t = names_for(pname);
	if (t) *v = (GLfloat)app_name(t, (GLuint)*v);
}
static void unmap_attachment(GLenum target, GLenum attachment, GLenum pname, GLint *v)
{
	GLint type = 0;
	if (pname != GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) return;
	glGetFramebufferAttachmentParameteriv(target, attachment, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
	if (type == GL_RENDERBUFFER) *v = (GLint)app_name(&rb_names, (GLuint)*v);
}
static void check_link(GLuint program)
{
	GLint ok = 1; glGetProgramiv(program, GL_LINK_STATUS, &ok);
	if (trace_programs) { GLint n = 0; glGetProgramiv(program, GL_ATTACHED_SHADERS, &n); LOGI("pdk gl: program %u linked: %d, %d shaders", program, ok, n); }
	if (ok) return;
	char log[512] = ""; glGetProgramInfoLog(program, sizeof log, NULL, log);
	LOGW("pdk gl: a program didn't link: %s", log);
}
/* How many values a glGet*v answers, by pname (the GLES 2 spec's state tables). */
static int get_count(GLenum pname)
{
	GLint n = 0;
	switch (pname) {
	case GL_ALIASED_LINE_WIDTH_RANGE: case GL_ALIASED_POINT_SIZE_RANGE: case GL_DEPTH_RANGE: case GL_MAX_VIEWPORT_DIMS: return 2;
	case GL_BLEND_COLOR: case GL_COLOR_CLEAR_VALUE: case GL_COLOR_WRITEMASK: case GL_SCISSOR_BOX: case GL_VIEWPORT: return 4;
	case GL_COMPRESSED_TEXTURE_FORMATS: glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &n); return n > 16 ? 16 : n;
	case GL_SHADER_BINARY_FORMATS: glGetIntegerv(GL_NUM_SHADER_BINARY_FORMATS, &n); return n > 16 ? 16 : n;
	default: return 1;
	}
}
/* How many values glGetUniform*v answers: the uniform's type, found by its location. */
static int uniform_count(GLuint program, GLint location)
{
	GLint count = 0; char name[256];
	glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
	for (GLint i = 0; i < count; i++) {
		GLint size; GLenum type;
		glGetActiveUniform(program, (GLuint)i, sizeof name, NULL, &size, &type, name);
		if (glGetUniformLocation(program, name) != location) continue;
		switch (type) {
		case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_BOOL_VEC2: return 2;
		case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_BOOL_VEC3: return 3;
		case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_BOOL_VEC4: case GL_FLOAT_MAT2: return 4;
		case GL_FLOAT_MAT3: return 9; case GL_FLOAT_MAT4: return 16;
		default: return 1;
		}
	}
	return 1;
}
#endif

/* The bytes glReadPixels writes for a w x h read: rows of the format's pixels, each padded to
   GL_PACK_ALIGNMENT. 0 for an empty read; an unknown format or type is taken at 16 bytes a
   pixel, the most any GLES read gives. */
static size_t read_size(GLsizei w, GLsizei h, GLenum format, GLenum type)
{
	if (w <= 0 || h <= 0) return 0;
	size_t bpp;
	switch (type) {
	case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: bpp = 2; break;
	case GL_UNSIGNED_BYTE:
		switch (format) {
		case GL_ALPHA: case GL_LUMINANCE: bpp = 1; break;
		case GL_LUMINANCE_ALPHA: bpp = 2; break;
		case GL_RGB: bpp = 3; break;
		default: bpp = 4;
		}
		break;
	default: bpp = 16;
	}
	GLint align = 4;
	glGetIntegerv(GL_PACK_ALIGNMENT, &align);
	if (align < 1) align = 1;
	size_t row = ((size_t)w * bpp + (size_t)align - 1) / (size_t)align * (size_t)align;
	return row * (size_t)h;
}

/* glReadPixels from the app's framebuffer (whichever the app has bound). */
static void app_read(struct reader *r)
{
	GLint x = (GLint)get_u32(r), y = (GLint)get_u32(r); GLsizei w = (GLsizei)get_u32(r), h = (GLsizei)get_u32(r);
	GLenum format = get_u32(r), type = get_u32(r); uint32_t n = get_u32(r);
	if (n > 64u << 20) n = 0;
	/* glReadPixels writes what w, h, the format and the pack alignment make, whatever size the
	   app's buffer was: the read gets room for that, and the app gets its own size back. */
	size_t need = read_size(w, h, format, type);
	if (need > 64u << 20) need = 0;
	uint8_t *p = n ? calloc(1, need > n ? need : n) : NULL;
	if (p && need) glReadPixels(x, y, w, h, format, type, p);
	reply(LPDK_GL_PIXELS, p, p ? n : 0);
	free(p);
}

/* ---- the replay ---- */
static void replay(struct ctx *c, const uint8_t *data, size_t len)
{
	struct reader r = { data, data + len };
	cur = c;
	while (r.p + 8 <= r.end) {
		uint32_t op = get_u32(&r), payload = get_u32(&r);
		if (r.p + payload > r.end) {
			static int told;
			if (told++ < 5) LOGW("pdk gl: a batch broke at op 0x%x, %u bytes declared, %d left", op, payload, (int)(r.end - r.p));
			break;
		}
		if (c->dump && op >= ATTRIB_OP) LOGI("pdk gl dump: %s %u bytes", op == ARRAY_OP ? "ARRAY" : op == ATTRIB_OP ? "ATTRIB" : op == SWAP_OP ? "SWAP" : "READ", payload);
		struct reader body = { r.p, r.p + payload };
		r.p += payload;
		if (op == ARRAY_OP) { take_array(&body, 0); continue; }
		if (op == ATTRIB_OP) { take_array(&body, 1); continue; }
		if (op == READ_OP) { app_read(&body); continue; }
		if (op == SWAP_OP) { app_swap(c); continue; }
		if (c->dump) {
			char line[200]; int n = snprintf(line, sizeof line, "%s", op < sizeof op_names / sizeof *op_names ? op_names[op] : "?");
			struct reader a = body;
			for (int i = 0; i < 8 && a.p + 4 <= a.end && n < (int)sizeof line - 12; i++) n += snprintf(line + n, sizeof line - n, " %x", get_u32(&a));
			LOGI("pdk gl dump: %s", line);
		}
		{
			struct reader rd_ = body;
			switch (op) {
#include REPLAY_INC
#if GLES_VERSION == 2
#include "gl2_custom.inc"
#endif
			default: break;
			}
		}
		/* With a dump, the middle of what is bound after each draw: how the picture builds up. */
		if (c->dump && op < sizeof op_names / sizeof *op_names && strncmp(op_names[op], "glDraw", 6) == 0) {
			GLint vp[4] = { 0 }; unsigned char px[4] = { 0 }, q[4] = { 0 };
			glGetIntegerv(GL_VIEWPORT, vp);
			glReadPixels(vp[0] + vp[2] / 2, vp[1] + vp[3] / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			glReadPixels(vp[0] + vp[2] / 4, vp[1] + vp[3] * 3 / 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, q);
			LOGI("pdk gl dump:   -> middle %02x%02x%02x%02x, upper left %02x%02x%02x%02x", px[0], px[1], px[2], px[3], q[0], q[1], q[2], q[3]);
		}
		/* The first errors, with the command that made them: checked closely at first, then now
		   and then, so an error after the first 200 frames is named with the command it was
		   seen after, not the one that made it. A dev switch, files/pdk/glerrors, checks after
		   every command and logs its first arguments: slow, for finding the one that fails. */
		if (c->errors < (c->check_all ? 200 : 20) && (c->check_all || c->frames < 200 || (c->frames & 63) == 0)) {
			GLenum e = glGetError();
			if (e) {
				char args[100] = ""; int n = 0; struct reader a = body;
				for (int i = 0; i < 6 && a.p + 4 <= a.end && n < (int)sizeof args - 12; i++) n += snprintf(args + n, sizeof args - n, " %x", get_u32(&a));
				c->errors++;
				LOGW("pdk gl: %s%s -> error 0x%x (frame %d)", op < sizeof op_names / sizeof *op_names ? op_names[op] : "?", c->check_all ? args : "", e, c->frames);
			}
		}
	}
}


void SDL_GL_SwapBuffers(void);
static int swaps;
int replay_frames(void) { return swaps; }
static void app_swap(struct ctx *c) {
  SDL_GL_SwapBuffers();
  swaps = ++c->frames;
  reply(LPDK_GL_ACK, NULL, 0);
}
/* Replays one batch and returns the answers to send back, already framed. */
const uint8_t *replay_batch(const uint8_t *batch, size_t len, size_t *out_len) {
  static struct ctx c;
  if (!gen_fb) gen_fb = glGenFramebuffers, gen_rb = glGenRenderbuffers, bind_fb = glBindFramebuffer;
  replies_len = 0;
  replay(&c, batch, len);
  *out_len = replies_len;
  return replies;
}
