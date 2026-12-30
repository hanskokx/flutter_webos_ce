// Network interfaces under Lunacy. glibc lists them over a netlink socket, which Android 11 and
// newer refuses to an app, so NetworkInterface.list fails and with it anything that looks for
// devices on the network. The ioctls still work. The executable's getifaddrs comes before libc's,
// so the engine's lists go through here; where libc's works, as on a TouchPad, it is used.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

// One entry of a list made here, told from libc's by where its name points.
struct entry {
  struct ifaddrs ifa;
  char name[IFNAMSIZ];
  struct sockaddr address, netmask;
};

static void free_entries(struct ifaddrs *list) {
  while (list) {
    struct ifaddrs *next = list->ifa_next;
    free(list);
    list = next;
  }
}

// The interfaces that are up and have an IPv4 address.
static int list_by_ioctl(struct ifaddrs **list) {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;

  struct ifreq found[64];
  struct ifconf all = {.ifc_len = sizeof found, .ifc_req = found};
  if (ioctl(fd, SIOCGIFCONF, &all) < 0) {
    close(fd);
    return -1;
  }

  struct ifaddrs **end = list;
  *list = NULL;
  for (int i = 0; i < all.ifc_len / (int)sizeof found[0]; i++) {
    struct entry *made = calloc(1, sizeof *made);
    if (!made) {
      free_entries(*list);
      *list = NULL;
      close(fd);
      return -1;
    }
    memcpy(made->name, found[i].ifr_name, IFNAMSIZ - 1);
    made->address = found[i].ifr_addr;
    made->ifa.ifa_name = made->name;
    made->ifa.ifa_addr = &made->address;

    struct ifreq asked = found[i];
    if (ioctl(fd, SIOCGIFFLAGS, &asked) == 0) made->ifa.ifa_flags = (unsigned short)asked.ifr_flags;
    asked = found[i];
    if (ioctl(fd, SIOCGIFNETMASK, &asked) == 0) {
      made->netmask = asked.ifr_netmask;
      made->ifa.ifa_netmask = &made->netmask;
    }

    *end = &made->ifa;
    end = &made->ifa.ifa_next;
  }
  close(fd);
  return 0;
}

int getifaddrs(struct ifaddrs **list) {
  static int (*real)(struct ifaddrs **);
  if (!real) real = (int (*)(struct ifaddrs **))dlsym(RTLD_NEXT, "getifaddrs");
  if (real(list) == 0) return 0;
  return list_by_ioctl(list);
}

void freeifaddrs(struct ifaddrs *list) {
  static void (*real)(struct ifaddrs *);
  if (!real) real = (void (*)(struct ifaddrs *))dlsym(RTLD_NEXT, "freeifaddrs");
  if (list && list->ifa_name == (char *)list + offsetof(struct entry, name)) {
    free_entries(list);
  } else if (list) {
    real(list);
  }
}
