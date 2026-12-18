#define _GNU_SOURCE
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/if_link.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "tire.h"
#include "xdp_loader.h"

struct tire_xdp {
  struct bpf_object *obj;
  int ifindex;
  struct tire_ingress *ingress;
  size_t map_len;
};

static const char *pick_object(const char *explicit_path, char *buf, size_t len) {
  if (explicit_path != NULL) {
    return explicit_path;
  }
  const char *env = getenv("TIRE_XDP_OBJECT");
  if (env != NULL) {
    return env;
  }
  if (access("./xdp.o", R_OK) == 0) {
    return "./xdp.o";
  }
  snprintf(buf, len, "/usr/local/share/tire/xdp.o");
  return buf;
}

int tire_xdp_attach(const char *ifname, const char *object_path, struct tire_xdp **out, struct tire_ingress **ingress) {
  char fallback[256];
  const char *path = pick_object(object_path, fallback, sizeof(fallback));
  struct tire_xdp *x = calloc(1, sizeof(*x));
  if (x == NULL) {
    return TIRE_ERR_NO_MEMORY;
  }
  x->ifindex = (int)if_nametoindex(ifname);
  if (x->ifindex == 0) {
    free(x);
    return TIRE_ERR_INVALID_ARGUMENT;
  }
  x->obj = bpf_object__open_file(path, NULL);
  if (x->obj == NULL || bpf_object__load(x->obj) != 0) {
    free(x);
    return TIRE_ERR_IO;
  }
  struct bpf_program *prog = bpf_object__find_program_by_name(x->obj, "tire_xdp_ingest");
  struct bpf_map *map = bpf_object__find_map_by_name(x->obj, "state_map");
  if (prog == NULL || map == NULL) {
    bpf_object__close(x->obj);
    free(x);
    return TIRE_ERR_IO;
  }
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  x->map_len = (sizeof(struct tire_ingress) + page - 1) & ~(page - 1);
  void *mem = mmap(NULL, x->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, bpf_map__fd(map), 0);
  if (mem == MAP_FAILED) {
    bpf_object__close(x->obj);
    free(x);
    return TIRE_ERR_IO;
  }
  x->ingress = mem;
  if (bpf_xdp_attach(x->ifindex, bpf_program__fd(prog), XDP_FLAGS_UPDATE_IF_NOEXIST, NULL) < 0) {
    munmap(mem, x->map_len);
    bpf_object__close(x->obj);
    free(x);
    return TIRE_ERR_IO;
  }
  *out = x;
  *ingress = x->ingress;
  return TIRE_OK;
}

void tire_xdp_detach(struct tire_xdp *x) {
  if (x == NULL) {
    return;
  }
  bpf_xdp_detach(x->ifindex, XDP_FLAGS_UPDATE_IF_NOEXIST, NULL);
  munmap(x->ingress, x->map_len);
  bpf_object__close(x->obj);
  free(x);
}
