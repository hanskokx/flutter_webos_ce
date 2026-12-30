// Joining a multicast group under QEMU. On a 64-bit-only device Lunacy runs ARM programs in
// QEMU, which does not pass the protocol-independent MCAST_JOIN_GROUP that the engine uses to
// Android, so nothing that listens for devices on the network starts. The IPv4 option QEMU does
// pass says the same. The executable's setsockopt comes before libc's.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>

int setsockopt(int fd, int level, int name, const void *value, socklen_t length) {
  static int (*real)(int, int, int, const void *, socklen_t);
  if (!real) real = (int (*)(int, int, int, const void *, socklen_t))dlsym(RTLD_NEXT, "setsockopt");
  int result = real(fd, level, name, value, length);
  if (result == 0) return 0;
  int failed = errno;

  if (failed == ENOPROTOOPT && level == IPPROTO_IP && (name == MCAST_JOIN_GROUP || name == MCAST_LEAVE_GROUP) &&
      length >= sizeof(struct group_req)) {
    const struct group_req *asked = value;
    if (asked->gr_group.ss_family == AF_INET) {
      struct ip_mreqn group = {
          .imr_multiaddr = ((const struct sockaddr_in *)&asked->gr_group)->sin_addr,
          .imr_ifindex = (int)asked->gr_interface,
      };
      return real(fd, level, name == MCAST_JOIN_GROUP ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &group, sizeof group);
    }
  }
  errno = failed;
  return -1;
}
