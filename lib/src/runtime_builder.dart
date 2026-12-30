import 'dart:convert';
import 'dart:io';
import 'dart:isolate';
import 'dart:typed_data';

import 'package:archive/archive.dart';
import 'package:crypto/crypto.dart';
import 'package:path/path.dart' as p;

import 'downloads.dart';
import 'elf.dart';
import 'engines.dart';
import 'errors.dart';
import 'fonts.dart';
import 'ndk.dart';
import 'sysroot.dart';

/// Bump when the commands below change, so that cached runtimes are rebuilt.
const _recipe = 22;

const _glibc = {
  'ld-2.19.so': ['ld', 'ld-linux-armhf.so.3'],
  'libc-2.19.so': ['libc.so.6'],
  'libm-2.19.so': ['libm.so.6'],
  'libdl-2.19.so': ['libdl.so.2'],
  'libpthread-2.19.so': ['libpthread.so.0'],
  'librt-2.19.so': ['librt.so.1'],
  // Looked up by name when the app resolves a host, so nothing links to them.
  'libnss_dns-2.19.so': ['libnss_dns.so.2'],
  'libresolv-2.19.so': ['libresolv.so.2'],
};

/// The C sources and vendored files that come with this package.
Future<Directory> nativeSources() async {
  final lib = await Isolate.resolvePackageUri(
    Uri.parse('package:flutter_webos_ce/src/runtime_builder.dart'),
  );
  return Directory(
    p.normalize(p.join(p.fromUri(lib), '..', '..', '..', 'native')),
  );
}

String _key(Directory native) {
  final files = native.listSync(recursive: true).whereType<File>().toList()
    ..sort((a, b) => a.path.compareTo(b.path));
  final all = BytesBuilder()..add(utf8.encode('$_recipe'));
  for (final file in files) {
    all
      ..add(utf8.encode(p.relative(file.path, from: native.path)))
      ..add(file.readAsBytesSync());
  }
  return '${sha256.convert(all.takeBytes())}'.substring(0, 12);
}

/// The engine in [archive], made ready to run on the device.
Uint8List _engineLibrary(File archive) {
  final engine = TarDecoder().decodeBytes(
    XZDecoder().decodeBytes(archive.readAsBytesSync()),
  );
  final library =
      engine.findFile('libflutter_engine.so') ??
      (throw BuildError('The engine download holds no libflutter_engine.so.'));
  return useAppSystemFonts(reorderRelPlt(library.readBytes()!));
}

/// The engine a debug package carries in place of the runtime's.
Future<Uint8List> debugEngine(Cache cache, String engineRevision) async {
  final download = await engineFor(engineRevision, debug: true);
  final files = await cache.fetch([download]);
  return _engineLibrary(files[download.name]!);
}

/// The launcher, the two Flutter programs and their libraries. They are the same
/// for every app, so they are built once.
Future<Directory> buildRuntime({
  required Cache cache,
  required String engineRevision,
  required Directory ndk,
}) async {
  final native = await nativeSources();
  final runtime = Directory(
    p.join(cache.root.path, 'runtime', '$engineRevision-${_key(native)}'),
  );
  if (runtime.existsSync()) return runtime;
  final engineFile = await engineFor(engineRevision);
  final sysroot = await assembleSysroot(cache);
  final files = await cache.fetch([engineFile]);

  // A folder of its own, so that two builds at once don't collide.
  runtime.parent.createSync(recursive: true);
  final work = runtime.parent.createTempSync('part-');
  Directory(p.join(work.path, 'lib')).createSync(recursive: true);
  final objects = Directory(p.join(work.path, 'objects'))..createSync();
  String out(String name) => p.join(work.path, name);
  String object(String name) => p.join(objects.path, name);
  String source(String name) => p.join(native.path, name);

  final clang = llvmTool(ndk, 'clang');
  final lld = llvmTool(ndk, 'ld.lld');
  Future<String> run(String tool, List<String> arguments) async {
    final result = await Process.run(tool, arguments);
    if (result.exitCode != 0) {
      throw BuildError('${p.basename(tool)} failed:\n${result.stderr}');
    }
    return (result.stdout as String).trim();
  }

  File(
    out('lib/libflutter_engine.so'),
  ).writeAsBytesSync(_engineLibrary(files[engineFile.name]!));
  for (final MapEntry(:key, :value) in _glibc.entries) {
    for (final name in value) {
      File(
        p.join(sysroot.path, 'lib', 'arm-linux-gnueabihf', key),
      ).copySync(out('lib/$name'));
    }
  }

  // The Flutter programs: hard-float, with their own glibc.
  final hard = [
    '--target=arm-linux-gnueabihf',
    '--sysroot=${sysroot.path}',
    '--gcc-toolchain=${p.join(sysroot.path, 'usr')}',
    '-march=armv7-a',
    '-mfpu=neon',
    '-mfloat-abi=hard',
    '-O2',
    for (final dir in [
      'host',
      'compat',
      'vendor/khronos',
      'vendor/flutter',
      'vendor/lunacy',
    ])
      '-I${source(dir)}',
  ];
  final link = [
    '-fuse-ld=$lld',
    '-static-libgcc',
    '-pthread',
    '-Wl,--dynamic-linker=lib/ld',
    '-Wl,--disable-new-dtags,-rpath,lib',
    '-Wl,--allow-shlib-undefined',
    '-L${out('lib')}',
    '-lflutter_engine',
    '-Wl,--export-dynamic',
    '-Wl,--no-as-needed',
    '-ldl',
    '-lm',
    '-lrt',
    '-lpthread',
  ];
  await run(clang, [
    ...hard,
    '-c',
    source('vendor/lunacy/libglesv2.c'),
    '-o',
    object('gles.o'),
  ]);
  await run(clang, [
    ...hard,
    source('host/main.c'),
    source('host/tasks.c'),
    source('host/textinput.c'),
    source('host/json.c'),
    source('host/layout.c'),
    source('host/platform.c'),
    source('host/dns.c'),
    source('host/ifaddrs.c'),
    source('host/multicast.c'),
    source('host/gpu.c'),
    object('gles.o'),
    ...link,
    '-o',
    out('flutter_host'),
  ]);
  await run(clang, [
    ...hard,
    source('host/main.c'),
    source('host/tasks.c'),
    source('host/textinput.c'),
    source('host/json.c'),
    source('host/layout.c'),
    source('host/platform.c'),
    source('host/dns.c'),
    source('host/ifaddrs.c'),
    source('host/multicast.c'),
    source('host/software.c'),
    ...link,
    '-o',
    out('host_sw'),
  ]);

  // Names the folders the app keeps its files in: see gio.c.
  await run(clang, [
    ...hard,
    '-shared',
    '-fPIC',
    source('host/gio.c'),
    '-fuse-ld=$lld',
    '-static-libgcc',
    '-Wl,-soname,libgio-2.0.so.0',
    '-o',
    out('lib/libgio-2.0.so.0'),
  ]);

  // What the sound library finds as JACK, its way out through the launcher.
  await run(clang, [
    ...hard,
    '-shared',
    '-fPIC',
    source('host/jack.c'),
    source('host/jack_connect.c'),
    '-fuse-ld=$lld',
    '-static-libgcc',
    '-Wl,-soname,libjack.so.0',
    '-lpthread',
    '-o',
    out('lib/libjack.so.0'),
  ]);

  // The launcher: soft-float, linked against stand-ins for the device's libraries.
  Directory(object('sys/gnu')).createSync(recursive: true);
  File(
    source('launcher/stubs-soft.h'),
  ).copySync(object('sys/gnu/stubs-soft.h'));
  final resources = await run(clang, ['-print-resource-dir']);
  const softTarget = [
    '--target=armv7-linux-gnueabi',
    '-mfloat-abi=softfp',
    '-mfpu=neon',
    '-O2',
    '-fno-pic',
    '-fno-stack-protector',
  ];
  final soft = [
    ...softTarget,
    '-nostdinc',
    '-isystem',
    p.join(resources, 'include'),
    '-isystem',
    object('sys'),
    '-isystem',
    source('vendor/khronos'),
    '-isystem',
    p.join(sysroot.path, 'usr', 'include', 'arm-linux-gnueabihf'),
    '-isystem',
    p.join(sysroot.path, 'usr', 'include'),
    '-I',
    source('vendor/lunacy'),
    '-I',
    source('launcher'),
  ];
  final launcher = <String>[];
  for (final name in [
    'start',
    'main',
    'log',
    'screen',
    'input',
    'programs',
    'replay',
    'audio',
    'bus',
    'tilt',
    'tilt_turn',
  ]) {
    launcher.add(object('$name.o'));
    await run(clang, [
      ...soft,
      '-c',
      source('launcher/$name.c'),
      '-o',
      launcher.last,
    ]);
  }
  final stubs = <String>[];
  for (final file in Directory(source('stubs')).listSync().whereType<File>()) {
    final soname = p.basenameWithoutExtension(file.path);
    final versioned = !soname.contains('SDL') && !soname.contains('GLES');
    final c = StringBuffer();
    for (final line in file.readAsLinesSync()) {
      final parts = line.split(' ');
      c.writeln(
        parts.length > 1
            ? 'char ${parts.first}[${parts.last}];'
            : 'void ${parts.first}(void) {}',
      );
    }
    File(object('$soname.c')).writeAsStringSync('$c');
    File(
      object('$soname.map'),
    ).writeAsStringSync('GLIBC_2.4 { global: *; };\n');
    stubs.add(object(soname));
    await run(clang, [
      ...softTarget,
      '-fPIC',
      '-w',
      '-fno-builtin',
      '-nostdlib',
      '-shared',
      '-fuse-ld=$lld',
      '-Wl,-soname,$soname',
      if (versioned) '-Wl,--version-script=${object('$soname.map')}',
      object('$soname.c'),
      '-o',
      stubs.last,
    ]);
  }
  final builtins = Directory(resources)
      .listSync(recursive: true)
      .whereType<File>()
      .firstWhere(
        (f) => f.path.endsWith('libclang_rt.builtins-arm-android.a'),
        orElse: () => throw BuildError('This NDK has no ARM builtins.'),
      );
  await run(lld, [
    '-o',
    out('launcher'),
    ...launcher,
    ...stubs..sort(),
    builtins.path,
    '--dynamic-linker=/lib/ld-linux.so.3',
    '-e',
    '_start',
    '--allow-shlib-undefined',
  ]);

  for (final name in [
    'launcher',
    'flutter_host',
    'host_sw',
    'lib/libjack.so.0',
    'lib/libgio-2.0.so.0',
  ]) {
    final file = File(out(name));
    file.writeAsBytesSync(reorderRelPlt(file.readAsBytesSync()));
  }
  objects.deleteSync(recursive: true);
  try {
    work.renameSync(runtime.path);
  } on FileSystemException {
    if (!runtime.existsSync()) rethrow;
    work.deleteSync(recursive: true); // Another build got there first.
  }
  return runtime;
}
