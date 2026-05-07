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

#ifndef EXTRACT_GPUINFO_REMOTE_H__
#define EXTRACT_GPUINFO_REMOTE_H__

#include <stdbool.h>

// Register a remote node to be polled. Must be called before
// gpuinfo_init_info_extraction(). The remote vendor's init() returns true iff
// at least one node has been registered. `label` and `ssh_target` are copied.
//
//   label       Display tag (also passed to the agent via --label) — appears
//               as the prefix in the device header and the process-list GPU
//               id column. Should be short (≤31 chars).
//   ssh_target  Argument passed to ssh (e.g. "pgx" or "user@pgx.lab"). May be
//               equal to label — caller decides.
//
// Returns true on success, false if the registration table is full or the
// label is too long.
bool remote_register_node(const char *label, const char *ssh_target);

#endif // EXTRACT_GPUINFO_REMOTE_H__
