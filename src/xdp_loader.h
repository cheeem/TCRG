// Loads and attaches the bundled XDP program and maps its state. Two interchangeable implementations are
// linked by the build system: xdp_loader.c (libbpf) or xdp_stub.c (no libbpf; returns TIRE_ERR_UNSUPPORTED).
#pragma once
#include "shared.h"

struct tire_xdp;

// Returns a tire_status. On success *ingress points at the mmap'd BPF array entry.
int tire_xdp_attach(const char *ifname, const char *object_path, struct tire_xdp **out, struct tire_ingress **ingress);
void tire_xdp_detach(struct tire_xdp *x);
