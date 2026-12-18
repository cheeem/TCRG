#include "tire.h"
#include "xdp_loader.h"

int tire_xdp_attach(const char *ifname, const char *object_path, struct tire_xdp **out, struct tire_ingress **ingress) {
  (void)ifname;
  (void)object_path;
  (void)out;
  (void)ingress;
  return TIRE_ERR_UNSUPPORTED;
}

void tire_xdp_detach(struct tire_xdp *x) {
  (void)x;
}
