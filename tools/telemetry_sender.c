// Hubble/Cilium-style telemetry generator: N synthetic nodes send UDP telemetry (tire_wire_packet) to the judge.
// Use it against the real XDP path (needs root + an interface), or against any UDP listener to inspect packets.
//   telemetry_sender <ip> [port=9999] [nodes=128] [hz=20] [schema_gen=1] [seconds=10] [scenario=steady|gray|crash]
// The node model matches tests/sim/sim.h: in-flight flows, cpu, http latency, 5xx rate, memory, tcp retransmits.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "shared.h"

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double gauss(void) {
  double u = ((double)rand() + 1.0) / ((double)RAND_MAX + 2.0);
  double v = ((double)rand() + 1.0) / ((double)RAND_MAX + 2.0);
  return sqrt(-2.0 * log(u)) * cos(6.283185307 * v);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <ip> [port] [nodes] [hz] [schema_gen] [seconds] [steady|gray|crash]\n", argv[0]);
    return 1;
  }
  const char *ip = argv[1];
  int port = argc > 2 ? atoi(argv[2]) : TELEMETRY_PORT;
  int nodes = argc > 3 ? atoi(argv[3]) : 128;
  double hz = argc > 4 ? atof(argv[4]) : 20.0;
  int gen = argc > 5 ? atoi(argv[5]) : 1;
  double seconds = argc > 6 ? atof(argv[6]) : 10.0;
  const char *scenario = argc > 7 ? argv[7] : "steady";
  if (nodes > NODES_CAP) {
    nodes = NODES_CAP;
  }

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons((uint16_t)port);
  if (inet_pton(AF_INET, ip, &dst.sin_addr) != 1) {
    fprintf(stderr, "bad ip\n");
    return 1;
  }

  double *load = malloc(sizeof(double) * (size_t)nodes);
  double *cap = malloc(sizeof(double) * (size_t)nodes);
  for (int i = 0; i < nodes; i++) {
    cap[i] = (double)(1 << (rand() % 3)); // small / medium / large machines
    load[i] = 0.55 + 0.1 * gauss();
  }
  double t0 = now_s();
  double period = 1.0 / hz;
  unsigned long sent = 0;
  while (now_s() - t0 < seconds) {
    double t = now_s() - t0;
    for (int i = 0; i < nodes; i++) {
      bool crashed = !strcmp(scenario, "crash") && t > seconds / 3.0 && i % 20 == 0;
      if (crashed) {
        continue;
      }
      bool gray = !strcmp(scenario, "gray") && t > seconds / 3.0 && i % 10 == 0;
      double rho = load[i] / cap[i] * (gray ? 8.0 : 1.0);
      if (rho > 0.99) {
        rho = 0.99;
      }
      double queue = rho / (1.0 - rho);
      struct tire_wire_packet pkt;
      memset(&pkt, 0, sizeof(pkt));
      pkt.node_id = (uint16_t)i;
      pkt.schema_gen = (uint16_t)gen;
      pkt.metrics[0] = (float)(queue * (1.0 + 0.05 * gauss()));  // in-flight flows
      pkt.metrics[1] = (float)rho;                               // cpu fraction
      pkt.metrics[2] = (float)(5.0 / cap[i] * (1.0 + queue));    // http latency ms
      pkt.metrics[3] = gray ? 0.02f : 0.0f;                      // 5xx rate
      pkt.metrics[4] = (float)(0.3 + 0.002 * queue);             // memory fraction
      pkt.metrics[5] = (float)(gray ? 5.0 : 0.1 * queue / 50.0); // tcp retransmits/s
      if (sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) > 0) {
        sent++;
      }
    }
    struct timespec ts = {0, (long)(period * 1e9)};
    nanosleep(&ts, NULL);
  }
  printf("sent %lu packets of %zu bytes (%s, %d nodes, %.0f Hz, schema_gen=%d)\n", sent,
         sizeof(struct tire_wire_packet), scenario, nodes, hz, gen);
  return 0;
}
