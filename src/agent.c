/*
 *
 * Copyright (C) 2026 knvtop contributors
 *
 * This file is part of Nvtop.
 *
 * Nvtop is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Nvtop is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with nvtop.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "nvtop/agent.h"

#include "cJSON.h"
#include "nvtop/extract_gpuinfo.h"
#include "nvtop/extract_gpuinfo_common.h"
#include "nvtop/time.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t agent_signal_exit = 0;

static void agent_term_handler(int sig) {
  (void)sig;
  agent_signal_exit = 1;
}

#define ADD_NUM_IF_VALID(obj, key, struct_ptr, field, prefix_id)                                                       \
  do {                                                                                                                 \
    if (VALUE_IS_VALID(field, (struct_ptr)->valid, prefix_id))                                                         \
      cJSON_AddNumberToObject((obj), key, (double)((struct_ptr)->field));                                              \
  } while (0)

// Use the existing macros to avoid relying on macro-in-macro tricks.
#define ADD_STATIC_NUM(obj, key, si, field)                                                                            \
  do {                                                                                                                 \
    if (GPUINFO_STATIC_FIELD_VALID((si), field))                                                                       \
      cJSON_AddNumberToObject((obj), key, (double)((si)->field));                                                      \
  } while (0)

#define ADD_DYNAMIC_NUM(obj, key, di, field)                                                                           \
  do {                                                                                                                 \
    if (GPUINFO_DYNAMIC_FIELD_VALID((di), field))                                                                      \
      cJSON_AddNumberToObject((obj), key, (double)((di)->field));                                                      \
  } while (0)

#define ADD_PROCESS_NUM(obj, key, p, field)                                                                            \
  do {                                                                                                                 \
    if (GPUINFO_PROCESS_FIELD_VALID((p), field))                                                                       \
      cJSON_AddNumberToObject((obj), key, (double)((p)->field));                                                       \
  } while (0)

static const char *process_type_str(enum gpu_process_type t) {
  switch (t) {
  case gpu_process_graphical:
    return "graphic";
  case gpu_process_compute:
    return "compute";
  case gpu_process_graphical_compute:
    return "graphic_compute";
  case gpu_process_unknown:
  default:
    return "unknown";
  }
}

static cJSON *static_info_to_json(const struct gpuinfo_static_info *si) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  if (GPUINFO_STATIC_FIELD_VALID(si, device_name))
    cJSON_AddStringToObject(o, "device_name", si->device_name);
  ADD_STATIC_NUM(o, "max_pcie_gen", si, max_pcie_gen);
  ADD_STATIC_NUM(o, "max_pcie_link_width", si, max_pcie_link_width);
  ADD_STATIC_NUM(o, "temperature_shutdown_threshold", si, temperature_shutdown_threshold);
  ADD_STATIC_NUM(o, "temperature_slowdown_threshold", si, temperature_slowdown_threshold);
  ADD_STATIC_NUM(o, "n_shared_cores", si, n_shared_cores);
  ADD_STATIC_NUM(o, "l2cache_size", si, l2cache_size);
  ADD_STATIC_NUM(o, "n_exec_engines", si, n_exec_engines);
  ADD_STATIC_NUM(o, "engine_count", si, engine_count);
  // These two are not behind a validity bit — always emit.
  cJSON_AddBoolToObject(o, "integrated_graphics", si->integrated_graphics);
  cJSON_AddBoolToObject(o, "encode_decode_shared", si->encode_decode_shared);
  return o;
}

static cJSON *dynamic_info_to_json(const struct gpuinfo_dynamic_info *di) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  ADD_DYNAMIC_NUM(o, "gpu_clock_speed", di, gpu_clock_speed);
  ADD_DYNAMIC_NUM(o, "gpu_clock_speed_max", di, gpu_clock_speed_max);
  ADD_DYNAMIC_NUM(o, "mem_clock_speed", di, mem_clock_speed);
  ADD_DYNAMIC_NUM(o, "mem_clock_speed_max", di, mem_clock_speed_max);
  ADD_DYNAMIC_NUM(o, "gpu_util_rate", di, gpu_util_rate);
  ADD_DYNAMIC_NUM(o, "mem_util_rate", di, mem_util_rate);
  ADD_DYNAMIC_NUM(o, "effective_load_rate", di, effective_load_rate);
  ADD_DYNAMIC_NUM(o, "encoder_rate", di, encoder_rate);
  ADD_DYNAMIC_NUM(o, "decoder_rate", di, decoder_rate);
  ADD_DYNAMIC_NUM(o, "total_memory", di, total_memory);
  ADD_DYNAMIC_NUM(o, "free_memory", di, free_memory);
  ADD_DYNAMIC_NUM(o, "used_memory", di, used_memory);
  ADD_DYNAMIC_NUM(o, "pcie_link_gen", di, pcie_link_gen);
  ADD_DYNAMIC_NUM(o, "pcie_link_width", di, pcie_link_width);
  ADD_DYNAMIC_NUM(o, "pcie_rx", di, pcie_rx);
  ADD_DYNAMIC_NUM(o, "pcie_tx", di, pcie_tx);
  ADD_DYNAMIC_NUM(o, "fan_speed", di, fan_speed);
  ADD_DYNAMIC_NUM(o, "fan_rpm", di, fan_rpm);
  ADD_DYNAMIC_NUM(o, "gpu_temp", di, gpu_temp);
  ADD_DYNAMIC_NUM(o, "power_draw", di, power_draw);
  ADD_DYNAMIC_NUM(o, "power_draw_max", di, power_draw_max);
  if (GPUINFO_DYNAMIC_FIELD_VALID(di, multi_instance_mode))
    cJSON_AddBoolToObject(o, "multi_instance_mode", di->multi_instance_mode);
  return o;
}

static cJSON *process_to_json(const struct gpu_process *p) {
  cJSON *o = cJSON_CreateObject();
  if (!o)
    return NULL;
  cJSON_AddStringToObject(o, "type", process_type_str(p->type));
  cJSON_AddNumberToObject(o, "pid", (double)p->pid);
  if (GPUINFO_PROCESS_FIELD_VALID(p, cmdline) && p->cmdline)
    cJSON_AddStringToObject(o, "cmdline", p->cmdline);
  if (GPUINFO_PROCESS_FIELD_VALID(p, user_name) && p->user_name)
    cJSON_AddStringToObject(o, "user", p->user_name);
  ADD_PROCESS_NUM(o, "gfx_engine_used", p, gfx_engine_used);
  ADD_PROCESS_NUM(o, "compute_engine_used", p, compute_engine_used);
  ADD_PROCESS_NUM(o, "enc_engine_used", p, enc_engine_used);
  ADD_PROCESS_NUM(o, "dec_engine_used", p, dec_engine_used);
  ADD_PROCESS_NUM(o, "gpu_usage", p, gpu_usage);
  ADD_PROCESS_NUM(o, "encode_usage", p, encode_usage);
  ADD_PROCESS_NUM(o, "decode_usage", p, decode_usage);
  ADD_PROCESS_NUM(o, "gpu_memory_usage", p, gpu_memory_usage);
  ADD_PROCESS_NUM(o, "gpu_memory_percentage", p, gpu_memory_percentage);
  ADD_PROCESS_NUM(o, "cpu_usage", p, cpu_usage);
  ADD_PROCESS_NUM(o, "cpu_memory_virt", p, cpu_memory_virt);
  ADD_PROCESS_NUM(o, "cpu_memory_res", p, cpu_memory_res);
  ADD_PROCESS_NUM(o, "gpu_cycles", p, gpu_cycles);
  ADD_PROCESS_NUM(o, "sample_delta", p, sample_delta);
  return o;
}

// Emit one NDJSON snapshot line. Returns 0 on success, -1 on write error
// (e.g. SIGPIPE / closed stdout).
static int emit_snapshot(struct list_head *devices, FILE *out, const char *label, uint64_t seq, int interval_ms) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return -1;

  cJSON_AddNumberToObject(root, "v", 1);
  cJSON_AddStringToObject(root, "node", label);

  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  // cJSON numbers are doubles; ns timestamps fit exactly up to 2^53 ≈ year 2255.
  cJSON_AddNumberToObject(root, "ts_unix_ns", (double)ns);
  cJSON_AddNumberToObject(root, "seq", (double)seq);
  cJSON_AddNumberToObject(root, "interval_ms", (double)interval_ms);

  cJSON *devices_arr = cJSON_CreateArray();
  if (!devices_arr) {
    cJSON_Delete(root);
    return -1;
  }
  cJSON_AddItemToObject(root, "devices", devices_arr);

  struct gpu_info *device;
  list_for_each_entry(device, devices, list) {
    cJSON *dev = cJSON_CreateObject();
    if (!dev)
      continue;
    cJSON_AddItemToArray(devices_arr, dev);

    cJSON_AddStringToObject(dev, "pdev", device->pdev);
    if (device->vendor && device->vendor->name)
      cJSON_AddStringToObject(dev, "vendor", device->vendor->name);

    cJSON_AddItemToObject(dev, "static", static_info_to_json(&device->static_info));
    cJSON_AddItemToObject(dev, "dynamic", dynamic_info_to_json(&device->dynamic_info));

    cJSON *procs = cJSON_CreateArray();
    cJSON_AddItemToObject(dev, "processes", procs);
    for (unsigned i = 0; i < device->processes_count; i++) {
      cJSON_AddItemToArray(procs, process_to_json(&device->processes[i]));
    }
  }

  char *json = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!json)
    return -1;

  int rc = 0;
  if (fputs(json, out) == EOF || fputc('\n', out) == EOF || fflush(out) == EOF)
    rc = -1;
  free(json);
  return rc;
}

// Returns true if stdin has reached EOF or had a read error (used as a "parent
// closed our pipe; exit cleanly" signal in the SSH-spawned case).
static bool stdin_closed(void) {
  struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN | POLLHUP, .revents = 0};
  int r = poll(&pfd, 1, 0);
  if (r <= 0)
    return false;
  if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
    return true;
  if (pfd.revents & POLLIN) {
    char buf[64];
    ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
    if (n == 0)
      return true;
    // If there's still data being fed in for some reason, we don't care.
  }
  return false;
}

int run_agent_mode(struct list_head *devices, int interval_ms, const char *label) {
  if (interval_ms < 50)
    interval_ms = 50;
  if (interval_ms > 60000)
    interval_ms = 60000;

  char hostname_buf[NODE_LABEL_LEN];
  if (!label || !*label) {
    if (gethostname(hostname_buf, sizeof(hostname_buf)) == 0) {
      hostname_buf[NODE_LABEL_LEN - 1] = '\0';
      label = hostname_buf;
    } else {
      label = "unknown";
    }
  }

  // We want SIGPIPE to terminate cleanly via our own handler (so cleanup runs)
  // rather than killing us instantly.
  struct sigaction sa = {0};
  sa.sa_handler = agent_term_handler;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  // SIGPIPE: we'd rather see EPIPE on writes than die abruptly.
  signal(SIGPIPE, SIG_IGN);

  // Make stdin non-blocking so our poll-based EOF detection is reliable.
  int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

  gpuinfo_populate_static_infos(devices);

  // Prime cycle-based metrics with one refresh + sleep before the first emit.
  gpuinfo_refresh_dynamic_info(devices);
  gpuinfo_refresh_processes(devices);
  gpuinfo_utilisation_rate(devices);

  uint64_t seq = 0;
  while (!agent_signal_exit && !stdin_closed()) {
    struct timespec tv = {.tv_sec = interval_ms / 1000, .tv_nsec = (long)(interval_ms % 1000) * 1000000L};
    nanosleep(&tv, NULL);

    gpuinfo_refresh_dynamic_info(devices);
    gpuinfo_refresh_processes(devices);
    gpuinfo_utilisation_rate(devices);
    gpuinfo_fix_dynamic_info_from_process_info(devices);

    if (emit_snapshot(devices, stdout, label, seq++, interval_ms) != 0) {
      // Most likely SIGPIPE / closed stdout — peer is gone. Exit quietly.
      break;
    }
  }

  return EXIT_SUCCESS;
}
