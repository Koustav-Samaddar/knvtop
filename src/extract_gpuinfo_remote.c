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

// Remote vendor backend: aggregates GPU stats from a peer node running
// `knvtop --agent` over SSH. Each registered node owns a worker pthread that
// reads NDJSON snapshots from the SSH child's stdout, parses them, and
// publishes via a two-buffer flip protected by a per-node mutex. The main
// thread's refresh_dynamic_info callback only locks for the duration of a
// shallow copy + per-process strdup loop, so the UI never blocks on the
// network.

#include "nvtop/extract_gpuinfo_remote.h"

#include "cJSON.h"
#include "nvtop/extract_gpuinfo_common.h"
#include "nvtop/time.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <poll.h>

// Forward declarations of vendor callbacks; defined at the bottom.
static bool gpuinfo_remote_init(void);
static void gpuinfo_remote_shutdown(void);
static const char *gpuinfo_remote_last_error_string(void);
static bool gpuinfo_remote_get_device_handles(struct list_head *devices, unsigned *count);
static void gpuinfo_remote_populate_static_info(struct gpu_info *gpu_info);
static void gpuinfo_remote_refresh_dynamic_info(struct gpu_info *gpu_info);
static void gpuinfo_remote_refresh_utilisation_rate(struct gpu_info *gpu_info);
static void gpuinfo_remote_refresh_running_processes(struct gpu_info *gpu_info);

struct gpu_vendor gpu_vendor_remote = {
    .init = gpuinfo_remote_init,
    .shutdown = gpuinfo_remote_shutdown,
    .last_error_string = gpuinfo_remote_last_error_string,
    .get_device_handles = gpuinfo_remote_get_device_handles,
    .populate_static_info = gpuinfo_remote_populate_static_info,
    .refresh_dynamic_info = gpuinfo_remote_refresh_dynamic_info,
    .refresh_utilisation_rate = gpuinfo_remote_refresh_utilisation_rate,
    .refresh_running_processes = gpuinfo_remote_refresh_running_processes,
    .name = "Remote",
};

void register_gpu_vendor(struct gpu_vendor *vendor);

__attribute__((constructor)) static void init_extract_gpuinfo_remote(void) { register_gpu_vendor(&gpu_vendor_remote); }

// ---------- Per-snapshot data structures ---------------------------------

struct remote_device_snapshot {
  char pdev[PDEV_LEN];
  struct gpuinfo_static_info static_info;
  struct gpuinfo_dynamic_info dynamic_info;
  struct gpu_process *processes;
  unsigned processes_count;
  unsigned processes_capacity;
};

struct remote_snapshot {
  struct remote_device_snapshot *devices;
  unsigned devices_count;
  unsigned devices_capacity;
  uint64_t seq;
};

// ---------- Per-node data -----------------------------------------------

struct remote_node {
  char label[NODE_LABEL_LEN];
  char ssh_target[256];

  pthread_t worker;
  bool worker_started;

  pthread_mutex_t lock;
  pthread_cond_t first_snapshot_cv;

  // Two snapshot buffers, pointer-flipped under `lock`. The worker only
  // writes `staging`. The main thread only reads `latest`. Swap atomically.
  struct remote_snapshot snapshot_a;
  struct remote_snapshot snapshot_b;
  struct remote_snapshot *staging;
  struct remote_snapshot *latest;

  nvtop_time last_recv_time;
  bool first_snapshot_received;

  pid_t ssh_pid;
  int ssh_stdout_fd;
  int ssh_stdin_fd; // write end of pipe to ssh child's stdin; closing it ⇒ EOF for the remote agent
  int shutdown_eventfd;
  volatile sig_atomic_t shutdown_requested;
};

// ---------- Module state -------------------------------------------------

#define MAX_REMOTE_NODES 8

static struct remote_node g_nodes[MAX_REMOTE_NODES];
static unsigned g_node_count = 0;
static const char *g_last_error = "no error";

// Tracks gpu_info_remote allocations so we can free them at shutdown.
struct gpu_info_remote {
  struct gpu_info base;
  struct remote_node *node;
  unsigned device_index; // index into snapshot's devices array
};

static struct gpu_info_remote *g_gpu_infos = NULL;
static unsigned g_gpu_info_count = 0;
static unsigned g_gpu_info_capacity = 0;

// ---------- Public registration -----------------------------------------

bool remote_register_node(const char *label, const char *ssh_target) {
  if (!label || !*label || !ssh_target || !*ssh_target)
    return false;
  if (g_node_count >= MAX_REMOTE_NODES) {
    g_last_error = "too many remote nodes registered";
    return false;
  }
  if (strlen(label) >= NODE_LABEL_LEN) {
    g_last_error = "remote node label too long";
    return false;
  }
  if (strlen(ssh_target) >= sizeof(g_nodes[0].ssh_target)) {
    g_last_error = "remote node SSH target too long";
    return false;
  }
  // Reject duplicate labels.
  for (unsigned i = 0; i < g_node_count; i++) {
    if (strcmp(g_nodes[i].label, label) == 0) {
      g_last_error = "duplicate remote node label";
      return false;
    }
  }
  struct remote_node *n = &g_nodes[g_node_count];
  memset(n, 0, sizeof(*n));
  strncpy(n->label, label, NODE_LABEL_LEN - 1);
  strncpy(n->ssh_target, ssh_target, sizeof(n->ssh_target) - 1);
  n->ssh_pid = -1;
  n->ssh_stdout_fd = -1;
  n->shutdown_eventfd = -1;
  n->ssh_stdin_fd = -1;
  pthread_mutex_init(&n->lock, NULL);
  pthread_cond_init(&n->first_snapshot_cv, NULL);
  n->staging = &n->snapshot_a;
  n->latest = &n->snapshot_b;
  g_node_count++;
  return true;
}

// ---------- JSON parsing helpers ----------------------------------------

#define PARSE_DYNAMIC_NUM(obj, key, di, field)                                                                         \
  do {                                                                                                                 \
    cJSON *_it = cJSON_GetObjectItemCaseSensitive((obj), key);                                                         \
    if (cJSON_IsNumber(_it))                                                                                           \
      SET_GPUINFO_DYNAMIC((di), field, (typeof((di)->field))_it->valuedouble);                                         \
  } while (0)

#define PARSE_STATIC_NUM(obj, key, si, field)                                                                          \
  do {                                                                                                                 \
    cJSON *_it = cJSON_GetObjectItemCaseSensitive((obj), key);                                                         \
    if (cJSON_IsNumber(_it))                                                                                           \
      SET_GPUINFO_STATIC((si), field, (typeof((si)->field))_it->valuedouble);                                          \
  } while (0)

#define PARSE_PROCESS_NUM(obj, key, p, field)                                                                          \
  do {                                                                                                                 \
    cJSON *_it = cJSON_GetObjectItemCaseSensitive((obj), key);                                                         \
    if (cJSON_IsNumber(_it))                                                                                           \
      SET_GPUINFO_PROCESS((p), field, (typeof((p)->field))_it->valuedouble);                                           \
  } while (0)

static enum gpu_process_type parse_process_type(const char *s) {
  if (!s)
    return gpu_process_unknown;
  if (strcmp(s, "graphic") == 0)
    return gpu_process_graphical;
  if (strcmp(s, "compute") == 0)
    return gpu_process_compute;
  if (strcmp(s, "graphic_compute") == 0)
    return gpu_process_graphical_compute;
  return gpu_process_unknown;
}

static void parse_static_into(struct gpuinfo_static_info *si, cJSON *obj) {
  RESET_ALL(si->valid);
  if (!obj)
    return;
  cJSON *name = cJSON_GetObjectItemCaseSensitive(obj, "device_name");
  if (cJSON_IsString(name) && name->valuestring) {
    strncpy(si->device_name, name->valuestring, MAX_DEVICE_NAME - 1);
    si->device_name[MAX_DEVICE_NAME - 1] = '\0';
    SET_VALID(gpuinfo_device_name_valid, si->valid);
  }
  PARSE_STATIC_NUM(obj, "max_pcie_gen", si, max_pcie_gen);
  PARSE_STATIC_NUM(obj, "max_pcie_link_width", si, max_pcie_link_width);
  PARSE_STATIC_NUM(obj, "temperature_shutdown_threshold", si, temperature_shutdown_threshold);
  PARSE_STATIC_NUM(obj, "temperature_slowdown_threshold", si, temperature_slowdown_threshold);
  PARSE_STATIC_NUM(obj, "n_shared_cores", si, n_shared_cores);
  PARSE_STATIC_NUM(obj, "l2cache_size", si, l2cache_size);
  PARSE_STATIC_NUM(obj, "n_exec_engines", si, n_exec_engines);
  PARSE_STATIC_NUM(obj, "engine_count", si, engine_count);
  cJSON *ig = cJSON_GetObjectItemCaseSensitive(obj, "integrated_graphics");
  if (cJSON_IsBool(ig))
    si->integrated_graphics = cJSON_IsTrue(ig);
  cJSON *eds = cJSON_GetObjectItemCaseSensitive(obj, "encode_decode_shared");
  if (cJSON_IsBool(eds))
    si->encode_decode_shared = cJSON_IsTrue(eds);
}

static void parse_dynamic_into(struct gpuinfo_dynamic_info *di, cJSON *obj) {
  RESET_ALL(di->valid);
  if (!obj)
    return;
  PARSE_DYNAMIC_NUM(obj, "gpu_clock_speed", di, gpu_clock_speed);
  PARSE_DYNAMIC_NUM(obj, "gpu_clock_speed_max", di, gpu_clock_speed_max);
  PARSE_DYNAMIC_NUM(obj, "mem_clock_speed", di, mem_clock_speed);
  PARSE_DYNAMIC_NUM(obj, "mem_clock_speed_max", di, mem_clock_speed_max);
  PARSE_DYNAMIC_NUM(obj, "gpu_util_rate", di, gpu_util_rate);
  PARSE_DYNAMIC_NUM(obj, "mem_util_rate", di, mem_util_rate);
  PARSE_DYNAMIC_NUM(obj, "effective_load_rate", di, effective_load_rate);
  PARSE_DYNAMIC_NUM(obj, "encoder_rate", di, encoder_rate);
  PARSE_DYNAMIC_NUM(obj, "decoder_rate", di, decoder_rate);
  PARSE_DYNAMIC_NUM(obj, "total_memory", di, total_memory);
  PARSE_DYNAMIC_NUM(obj, "free_memory", di, free_memory);
  PARSE_DYNAMIC_NUM(obj, "used_memory", di, used_memory);
  PARSE_DYNAMIC_NUM(obj, "pcie_link_gen", di, pcie_link_gen);
  PARSE_DYNAMIC_NUM(obj, "pcie_link_width", di, pcie_link_width);
  PARSE_DYNAMIC_NUM(obj, "pcie_rx", di, pcie_rx);
  PARSE_DYNAMIC_NUM(obj, "pcie_tx", di, pcie_tx);
  PARSE_DYNAMIC_NUM(obj, "fan_speed", di, fan_speed);
  PARSE_DYNAMIC_NUM(obj, "fan_rpm", di, fan_rpm);
  PARSE_DYNAMIC_NUM(obj, "gpu_temp", di, gpu_temp);
  PARSE_DYNAMIC_NUM(obj, "power_draw", di, power_draw);
  PARSE_DYNAMIC_NUM(obj, "power_draw_max", di, power_draw_max);
  cJSON *mim = cJSON_GetObjectItemCaseSensitive(obj, "multi_instance_mode");
  if (cJSON_IsBool(mim))
    SET_GPUINFO_DYNAMIC(di, multi_instance_mode, cJSON_IsTrue(mim));
}

static void parse_process_into(struct gpu_process *p, cJSON *obj) {
  // Strings are owned by the snapshot. Free old ones before overwriting.
  free(p->cmdline);
  free(p->user_name);
  memset(p, 0, sizeof(*p));

  cJSON *type = cJSON_GetObjectItemCaseSensitive(obj, "type");
  p->type = parse_process_type(cJSON_IsString(type) ? type->valuestring : NULL);

  cJSON *pid = cJSON_GetObjectItemCaseSensitive(obj, "pid");
  if (cJSON_IsNumber(pid))
    p->pid = (pid_t)pid->valuedouble;

  cJSON *cmdline = cJSON_GetObjectItemCaseSensitive(obj, "cmdline");
  if (cJSON_IsString(cmdline) && cmdline->valuestring) {
    p->cmdline = strdup(cmdline->valuestring);
    if (p->cmdline)
      SET_VALID(gpuinfo_process_cmdline_valid, p->valid);
  }
  cJSON *user = cJSON_GetObjectItemCaseSensitive(obj, "user");
  if (cJSON_IsString(user) && user->valuestring) {
    p->user_name = strdup(user->valuestring);
    if (p->user_name)
      SET_VALID(gpuinfo_process_user_name_valid, p->valid);
  }

  PARSE_PROCESS_NUM(obj, "gfx_engine_used", p, gfx_engine_used);
  PARSE_PROCESS_NUM(obj, "compute_engine_used", p, compute_engine_used);
  PARSE_PROCESS_NUM(obj, "enc_engine_used", p, enc_engine_used);
  PARSE_PROCESS_NUM(obj, "dec_engine_used", p, dec_engine_used);
  PARSE_PROCESS_NUM(obj, "gpu_usage", p, gpu_usage);
  PARSE_PROCESS_NUM(obj, "encode_usage", p, encode_usage);
  PARSE_PROCESS_NUM(obj, "decode_usage", p, decode_usage);
  PARSE_PROCESS_NUM(obj, "gpu_memory_usage", p, gpu_memory_usage);
  PARSE_PROCESS_NUM(obj, "gpu_memory_percentage", p, gpu_memory_percentage);
  PARSE_PROCESS_NUM(obj, "cpu_usage", p, cpu_usage);
  PARSE_PROCESS_NUM(obj, "cpu_memory_virt", p, cpu_memory_virt);
  PARSE_PROCESS_NUM(obj, "cpu_memory_res", p, cpu_memory_res);
  PARSE_PROCESS_NUM(obj, "gpu_cycles", p, gpu_cycles);
  PARSE_PROCESS_NUM(obj, "sample_delta", p, sample_delta);
}

static bool ensure_devices_capacity(struct remote_snapshot *s, unsigned want) {
  if (s->devices_capacity >= want)
    return true;
  unsigned new_cap = s->devices_capacity ? s->devices_capacity * 2 : 4;
  while (new_cap < want)
    new_cap *= 2;
  struct remote_device_snapshot *p = realloc(s->devices, new_cap * sizeof(*p));
  if (!p)
    return false;
  // Zero the freshly-allocated tail so process pointers start as NULL.
  memset(p + s->devices_capacity, 0, (new_cap - s->devices_capacity) * sizeof(*p));
  s->devices = p;
  s->devices_capacity = new_cap;
  return true;
}

static bool ensure_processes_capacity(struct remote_device_snapshot *d, unsigned want) {
  if (d->processes_capacity >= want)
    return true;
  unsigned new_cap = d->processes_capacity ? d->processes_capacity * 2 : 4;
  while (new_cap < want)
    new_cap *= 2;
  struct gpu_process *p = realloc(d->processes, new_cap * sizeof(*p));
  if (!p)
    return false;
  memset(p + d->processes_capacity, 0, (new_cap - d->processes_capacity) * sizeof(*p));
  d->processes = p;
  d->processes_capacity = new_cap;
  return true;
}

// Parse one NDJSON line into the worker's staging snapshot, then atomically
// swap with `latest` under the node's mutex. Tolerates malformed lines by
// skipping them.
static void parse_and_publish(struct remote_node *node, char *line) {
  cJSON *root = cJSON_Parse(line);
  if (!root)
    return;
  cJSON *devices = cJSON_GetObjectItemCaseSensitive(root, "devices");
  if (!cJSON_IsArray(devices)) {
    cJSON_Delete(root);
    return;
  }

  unsigned dev_count = (unsigned)cJSON_GetArraySize(devices);
  if (!ensure_devices_capacity(node->staging, dev_count > 0 ? dev_count : 1)) {
    cJSON_Delete(root);
    return;
  }
  // Drop any process strings from the previous use of this staging slot;
  // parse_process_into will free them too, but it only handles slots we
  // touch this round. Anything beyond `dev_count` keeps its old contents
  // (harmless — readers respect `devices_count`).
  for (unsigned i = 0; i < dev_count; i++) {
    struct remote_device_snapshot *dst = &node->staging->devices[i];
    cJSON *dev = cJSON_GetArrayItem(devices, i);
    cJSON *pdev = cJSON_GetObjectItemCaseSensitive(dev, "pdev");
    if (cJSON_IsString(pdev) && pdev->valuestring) {
      strncpy(dst->pdev, pdev->valuestring, PDEV_LEN - 1);
      dst->pdev[PDEV_LEN - 1] = '\0';
    }
    parse_static_into(&dst->static_info, cJSON_GetObjectItemCaseSensitive(dev, "static"));
    parse_dynamic_into(&dst->dynamic_info, cJSON_GetObjectItemCaseSensitive(dev, "dynamic"));

    cJSON *procs = cJSON_GetObjectItemCaseSensitive(dev, "processes");
    unsigned proc_count = cJSON_IsArray(procs) ? (unsigned)cJSON_GetArraySize(procs) : 0;
    // Free strings on slots beyond the new process count (they may have held
    // strdup'd cmdline/user from a prior longer snapshot).
    for (unsigned j = proc_count; j < dst->processes_count; j++) {
      free(dst->processes[j].cmdline);
      free(dst->processes[j].user_name);
      dst->processes[j].cmdline = NULL;
      dst->processes[j].user_name = NULL;
    }
    if (proc_count > 0 && !ensure_processes_capacity(dst, proc_count)) {
      proc_count = dst->processes_capacity;
    }
    dst->processes_count = proc_count;
    for (unsigned j = 0; j < proc_count; j++) {
      parse_process_into(&dst->processes[j], cJSON_GetArrayItem(procs, (int)j));
    }
  }
  node->staging->devices_count = dev_count;

  cJSON *seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
  if (cJSON_IsNumber(seq))
    node->staging->seq = (uint64_t)seq->valuedouble;

  // Atomic publish: pointer swap under mutex.
  pthread_mutex_lock(&node->lock);
  struct remote_snapshot *tmp = node->latest;
  node->latest = node->staging;
  node->staging = tmp;
  nvtop_get_current_time(&node->last_recv_time);
  if (!node->first_snapshot_received) {
    node->first_snapshot_received = true;
    pthread_cond_broadcast(&node->first_snapshot_cv);
  }
  pthread_mutex_unlock(&node->lock);

  cJSON_Delete(root);
}

// ---------- Worker thread -----------------------------------------------

static pid_t spawn_ssh(struct remote_node *node, int *out_stdout_fd, int *out_stdin_fd) {
  int sout[2];
  int sin[2];
  if (pipe(sout) < 0)
    return -1;
  if (pipe(sin) < 0) {
    close(sout[0]);
    close(sout[1]);
    return -1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(sout[0]);
    close(sout[1]);
    close(sin[0]);
    close(sin[1]);
    return -1;
  }
  if (pid == 0) {
    // Child: redirect stdin from sin[0], stdout to sout[1]. Leave stderr alone
    // so ssh / agent diagnostics still reach the user's terminal.
    dup2(sin[0], STDIN_FILENO);
    dup2(sout[1], STDOUT_FILENO);
    close(sout[0]);
    close(sout[1]);
    close(sin[0]);
    close(sin[1]);

    // Development affordance: KNVTOP_REMOTE_CMD lets you bypass ssh entirely
    // (run the command via `/bin/sh -c $cmd`). Useful for end-to-end testing
    // without SSH set up (just point at a local `knvtop --agent`).
    const char *override = getenv("KNVTOP_REMOTE_CMD");
    if (override && *override) {
      execlp("/bin/sh", "sh", "-c", override, (char *)NULL);
      fprintf(stderr, "remote[%s]: failed to exec sh: %s\n", node->label, strerror(errno));
      _exit(127);
    }

    // Build the remote command. SSH joins all args after the destination
    // hostname into a single command string before sending to the remote
    // shell, so we MUST pass the whole "bash -lc '…'" as a single arg —
    // splitting it across multiple argv entries would let SSH eat the quoting.
    //
    // We invoke via `bash -lc` so the agent is resolved from the user's
    // login PATH (which on Ubuntu picks up ~/bin via ~/.profile). Without
    // the login shell, sshd's non-interactive bash -c wouldn't source
    // ~/.profile and ~/bin entries would be invisible.
    char remote_cmd[512];
    snprintf(remote_cmd, sizeof(remote_cmd), "bash -lc 'exec knvtop --agent --label %s -d 1'", node->label);

    char *argv[] = {
        "ssh",
        "-o", "ServerAliveInterval=10",
        "-o", "ServerAliveCountMax=3",
        "-o", "BatchMode=yes",
        "-T",
        node->ssh_target,
        remote_cmd,
        NULL,
    };
    execvp("ssh", argv);
    fprintf(stderr, "remote[%s]: failed to exec ssh: %s\n", node->label, strerror(errno));
    _exit(127);
  }
  close(sout[1]);
  close(sin[0]);
  // Non-blocking on the stdout read side; poll gates it, this is belt-and-suspenders.
  int flags = fcntl(sout[0], F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(sout[0], F_SETFL, flags | O_NONBLOCK);
  *out_stdout_fd = sout[0];
  *out_stdin_fd = sin[1];
  return pid;
}

// Sleep up to `seconds`, returning early if shutdown_eventfd fires. Returns
// true if shutdown was signaled, false otherwise (timeout completed).
static bool sleep_or_shutdown(struct remote_node *node, unsigned seconds) {
  if (seconds == 0)
    return false;
  struct pollfd pfd = {.fd = node->shutdown_eventfd, .events = POLLIN, .revents = 0};
  int r = poll(&pfd, 1, (int)(seconds * 1000));
  return (r > 0 && (pfd.revents & POLLIN));
}

// Tear down a single ssh-child session: close pipes, kill child, reap. Leaves
// the per-snapshot buffers and `latest` untouched so the consumer keeps
// rendering the last known values (with a growing STALE banner) until the
// next session reconnects.
static void teardown_ssh_session(struct remote_node *node) {
  if (node->ssh_stdin_fd >= 0) {
    close(node->ssh_stdin_fd);
    node->ssh_stdin_fd = -1;
  }
  if (node->ssh_stdout_fd >= 0) {
    close(node->ssh_stdout_fd);
    node->ssh_stdout_fd = -1;
  }
  if (node->ssh_pid > 0) {
    kill(node->ssh_pid, SIGTERM);
    int status = 0;
    waitpid(node->ssh_pid, &status, 0);
    node->ssh_pid = -1;
  }
}

static void *remote_worker_main(void *arg) {
  struct remote_node *node = arg;

  unsigned backoff_seconds = 1;
  const unsigned max_backoff = 30;

  while (!node->shutdown_requested) {
    pid_t pid = spawn_ssh(node, &node->ssh_stdout_fd, &node->ssh_stdin_fd);
    if (pid < 0) {
      fprintf(stderr, "remote[%s]: failed to spawn ssh; will retry in %us\n", node->label, backoff_seconds);
      if (sleep_or_shutdown(node, backoff_seconds))
        break;
      backoff_seconds = backoff_seconds * 2 > max_backoff ? max_backoff : backoff_seconds * 2;
      continue;
    }
    node->ssh_pid = pid;

    char buf[16384];
    size_t buf_used = 0;
    bool got_any_data = false;

    while (!node->shutdown_requested) {
      struct pollfd pfds[2] = {
          {.fd = node->ssh_stdout_fd, .events = POLLIN, .revents = 0},
          {.fd = node->shutdown_eventfd, .events = POLLIN, .revents = 0},
      };
      int r = poll(pfds, 2, 1000);
      if (r < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (pfds[1].revents & POLLIN)
        goto shutdown_exit; // shutdown signaled; jump past the reconnect loop
      if (!(pfds[0].revents & (POLLIN | POLLHUP | POLLERR)))
        continue;

      if (buf_used >= sizeof(buf) - 1) {
        buf_used = 0;
      }
      ssize_t n = read(node->ssh_stdout_fd, buf + buf_used, sizeof(buf) - buf_used - 1);
      if (n == 0)
        break; // EOF — ssh / agent exited
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
          continue;
        break;
      }
      buf_used += (size_t)n;
      buf[buf_used] = '\0';
      got_any_data = true;

      char *line = buf;
      char *nl;
      while ((nl = memchr(line, '\n', buf + buf_used - line)) != NULL) {
        *nl = '\0';
        if (line < nl)
          parse_and_publish(node, line);
        line = nl + 1;
      }
      size_t remaining = (size_t)(buf + buf_used - line);
      if (remaining > 0 && line != buf)
        memmove(buf, line, remaining);
      buf_used = remaining;
    }

    teardown_ssh_session(node);

    if (got_any_data) {
      // Successful session — reset backoff so the first reconnect is immediate.
      backoff_seconds = 1;
    }

    if (node->shutdown_requested)
      break;

    fprintf(stderr, "remote[%s]: ssh session ended; reconnecting in %us\n", node->label, backoff_seconds);
    if (sleep_or_shutdown(node, backoff_seconds))
      break;
    backoff_seconds = backoff_seconds * 2 > max_backoff ? max_backoff : backoff_seconds * 2;
  }

shutdown_exit:
  teardown_ssh_session(node);
  return NULL;
}

// ---------- Vendor callback implementations -----------------------------

static bool gpuinfo_remote_init(void) {
  if (g_node_count == 0)
    return false; // no remotes registered ⇒ vendor inactive
  // Spawn a worker per node.
  for (unsigned i = 0; i < g_node_count; i++) {
    struct remote_node *n = &g_nodes[i];
    n->shutdown_eventfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (n->shutdown_eventfd < 0) {
      fprintf(stderr, "remote[%s]: eventfd failed: %s\n", n->label, strerror(errno));
      g_last_error = "eventfd failed";
      continue;
    }
    if (pthread_create(&n->worker, NULL, remote_worker_main, n) == 0) {
      n->worker_started = true;
    } else {
      fprintf(stderr, "remote[%s]: pthread_create failed\n", n->label);
    }
  }
  return true;
}

static const char *gpuinfo_remote_last_error_string(void) { return g_last_error; }

static bool gpuinfo_remote_get_device_handles(struct list_head *devices, unsigned *count) {
  *count = 0;

  for (unsigned i = 0; i < g_node_count; i++) {
    struct remote_node *n = &g_nodes[i];
    if (!n->worker_started)
      continue;

    // Wait up to 5 seconds for the first snapshot to enumerate devices.
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;

    pthread_mutex_lock(&n->lock);
    while (!n->first_snapshot_received) {
      int rc = pthread_cond_timedwait(&n->first_snapshot_cv, &n->lock, &deadline);
      if (rc == ETIMEDOUT)
        break;
    }
    unsigned dev_count = n->first_snapshot_received ? n->latest->devices_count : 0;
    pthread_mutex_unlock(&n->lock);

    if (dev_count == 0) {
      fprintf(stderr, "remote[%s]: no first snapshot within 5s; this node will be skipped\n", n->label);
      continue;
    }

    // Allocate gpu_info entries (one per remote device) and stash for cleanup.
    if (g_gpu_info_count + dev_count > g_gpu_info_capacity) {
      unsigned new_cap = g_gpu_info_capacity ? g_gpu_info_capacity * 2 : 8;
      while (new_cap < g_gpu_info_count + dev_count)
        new_cap *= 2;
      struct gpu_info_remote *p = realloc(g_gpu_infos, new_cap * sizeof(*p));
      if (!p) {
        g_last_error = "out of memory";
        return false;
      }
      g_gpu_infos = p;
      g_gpu_info_capacity = new_cap;
    }

    pthread_mutex_lock(&n->lock);
    for (unsigned d = 0; d < dev_count; d++) {
      struct gpu_info_remote *gi = &g_gpu_infos[g_gpu_info_count++];
      memset(gi, 0, sizeof(*gi));
      gi->base.vendor = &gpu_vendor_remote;
      gi->node = n;
      gi->device_index = d;
      strncpy(gi->base.node_label, n->label, NODE_LABEL_LEN - 1);
      strncpy(gi->base.pdev, n->latest->devices[d].pdev, PDEV_LEN - 1);
      list_add_tail(&gi->base.list, devices);
      (*count)++;
    }
    pthread_mutex_unlock(&n->lock);
  }
  return true;
}

static void gpuinfo_remote_populate_static_info(struct gpu_info *base) {
  struct gpu_info_remote *gi = (struct gpu_info_remote *)base;
  pthread_mutex_lock(&gi->node->lock);
  if (gi->node->latest && gi->device_index < gi->node->latest->devices_count) {
    base->static_info = gi->node->latest->devices[gi->device_index].static_info;
  }
  pthread_mutex_unlock(&gi->node->lock);
}

// Free per-process strdup'd strings owned by gpu_info->processes.
static void free_process_strings(struct gpu_info *base) {
  for (unsigned i = 0; i < base->processes_count; i++) {
    free(base->processes[i].cmdline);
    free(base->processes[i].user_name);
    base->processes[i].cmdline = NULL;
    base->processes[i].user_name = NULL;
  }
}

static bool ensure_gpu_info_processes_capacity(struct gpu_info *base, unsigned want) {
  if (base->processes_array_size >= want)
    return true;
  unsigned new_cap = base->processes_array_size ? base->processes_array_size * 2 : 4;
  while (new_cap < want)
    new_cap *= 2;
  struct gpu_process *p = realloc(base->processes, new_cap * sizeof(*p));
  if (!p)
    return false;
  memset(p + base->processes_array_size, 0, (new_cap - base->processes_array_size) * sizeof(*p));
  base->processes = p;
  base->processes_array_size = new_cap;
  return true;
}

static void gpuinfo_remote_refresh_dynamic_info(struct gpu_info *base) {
  struct gpu_info_remote *gi = (struct gpu_info_remote *)base;
  struct remote_node *n = gi->node;

  pthread_mutex_lock(&n->lock);
  if (n->latest && gi->device_index < n->latest->devices_count) {
    base->dynamic_info = n->latest->devices[gi->device_index].dynamic_info;
  }
  // Compute age of the latest snapshot in nanoseconds (consumer-local clock).
  // This is what the UI uses for the STALE banner and what save_to_ring uses
  // to decide whether to push a gap marker. Using local clock means agent
  // clock skew doesn't matter.
  if (n->first_snapshot_received) {
    nvtop_time now;
    nvtop_get_current_time(&now);
    uint64_t age_ns = nvtop_difftime_u64(n->last_recv_time, now);
    SET_GPUINFO_DYNAMIC(&base->dynamic_info, remote_age_ns, age_ns);
  }
  pthread_mutex_unlock(&n->lock);
}

static void gpuinfo_remote_refresh_utilisation_rate(struct gpu_info *base) {
  // No-op: utilisation values arrive pre-computed in dynamic_info via the
  // remote agent.
  (void)base;
}

static void gpuinfo_remote_refresh_running_processes(struct gpu_info *base) {
  struct gpu_info_remote *gi = (struct gpu_info_remote *)base;
  struct remote_node *n = gi->node;

  // The framework reset processes_count = 0 just before this call, but didn't
  // free the per-process strdup'd strings — we own those, so free now before
  // we overwrite them.
  free_process_strings(base);

  pthread_mutex_lock(&n->lock);
  if (!n->latest || gi->device_index >= n->latest->devices_count) {
    pthread_mutex_unlock(&n->lock);
    return;
  }
  const struct remote_device_snapshot *src = &n->latest->devices[gi->device_index];
  unsigned want = src->processes_count;
  if (want > 0 && !ensure_gpu_info_processes_capacity(base, want)) {
    pthread_mutex_unlock(&n->lock);
    return;
  }
  for (unsigned i = 0; i < want; i++) {
    base->processes[i] = src->processes[i];
    base->processes[i].cmdline = src->processes[i].cmdline ? strdup(src->processes[i].cmdline) : NULL;
    base->processes[i].user_name = src->processes[i].user_name ? strdup(src->processes[i].user_name) : NULL;
  }
  base->processes_count = want;
  pthread_mutex_unlock(&n->lock);
}

static void free_remote_snapshot(struct remote_snapshot *s) {
  for (unsigned d = 0; d < s->devices_capacity; d++) {
    for (unsigned p = 0; p < s->devices[d].processes_capacity; p++) {
      free(s->devices[d].processes[p].cmdline);
      free(s->devices[d].processes[p].user_name);
    }
    free(s->devices[d].processes);
  }
  free(s->devices);
  s->devices = NULL;
  s->devices_capacity = 0;
  s->devices_count = 0;
}

static void gpuinfo_remote_shutdown(void) {
  // Signal each worker, join, free buffers.
  for (unsigned i = 0; i < g_node_count; i++) {
    struct remote_node *n = &g_nodes[i];
    if (n->worker_started) {
      n->shutdown_requested = 1;
      uint64_t one = 1;
      if (n->shutdown_eventfd >= 0) {
        ssize_t wr = write(n->shutdown_eventfd, &one, sizeof(one));
        (void)wr; // best-effort wakeup; pthread_join will block until done either way
      }
      pthread_join(n->worker, NULL);
      n->worker_started = false;
    }
    if (n->shutdown_eventfd >= 0) {
      close(n->shutdown_eventfd);
      n->shutdown_eventfd = -1;
    }
    free_remote_snapshot(&n->snapshot_a);
    free_remote_snapshot(&n->snapshot_b);
    pthread_mutex_destroy(&n->lock);
    pthread_cond_destroy(&n->first_snapshot_cv);
  }
  // Free per-device gpu_info_remote backing storage. Note: the central
  // gpuinfo_shutdown_info_extraction has already free()'d each device's
  // `processes` array (extract_gpuinfo.c:82) by the time this runs, so we
  // MUST NOT touch `base.processes` here. Per-process strdup'd strings from
  // the most recent refresh are unreachable now and will be reclaimed by the
  // OS on process exit (bounded leak, only at program shutdown).
  free(g_gpu_infos);
  g_gpu_infos = NULL;
  g_gpu_info_count = 0;
  g_gpu_info_capacity = 0;
  g_node_count = 0;
}
