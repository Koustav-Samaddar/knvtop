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

#ifndef NVTOP_AGENT_H__
#define NVTOP_AGENT_H__

#include "list.h"

// Run knvtop in agent mode: emit one NDJSON snapshot per `interval_ms` to stdout
// and exit cleanly when stdin reaches EOF (i.e. the SSH client closed). Returns
// an exit code suitable for main(). `devices` must already be initialized via
// gpuinfo_init_info_extraction. `label` is the node label embedded in each
// snapshot (NULL ⇒ use gethostname).
int run_agent_mode(struct list_head *devices, int interval_ms, const char *label);

#endif // NVTOP_AGENT_H__
