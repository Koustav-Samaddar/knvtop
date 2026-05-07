/*
 *
 * Copyright (C) 2021 Maxime Schmitt <maxime.schmitt91@gmail.com>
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

#ifndef INTERFACE_RING_BUFFER_H__
#define INTERFACE_RING_BUFFER_H__

#include <assert.h>
#include <stdint.h>

// Three parallel buffers per ring:
//   [0] = (start, end) index pairs                        — INTERFACE_RING_BUFFER_INDICES
//   [1] = the actual values (one unsigned per slot)       — INTERFACE_RING_BUFFER_DATA
//   [2] = sample validity bits (one uint8_t per slot)     — INTERFACE_RING_BUFFER_VALID
// Slot validity supports the multi-node aggregation feature: when a remote
// node fails to deliver a fresh sample for a tick, the consumer pushes a
// "gap" (valid=0) so the plot can render an explicit gap instead of
// extrapolating across the missing tick.
typedef struct interface_ring_buffer_st {
  unsigned monitored_dev_count;
  unsigned per_device_data_saved;
  unsigned buffer_size;
  void *ring_buffer[3];
} interface_ring_buffer;

#define INTERFACE_RING_BUFFER_DATA(ring_buffer_ptr, name)                                                              \
  unsigned(*name)[ring_buffer_ptr->per_device_data_saved][ring_buffer_ptr->buffer_size] =                              \
      (unsigned(*)[ring_buffer_ptr->per_device_data_saved][ring_buffer_ptr->buffer_size])                              \
          ring_buffer_ptr->ring_buffer[1];

#define INTERFACE_RING_BUFFER_INDICES(ring_buffer_ptr, name)                                                           \
  unsigned(*name)[ring_buffer_ptr->per_device_data_saved][2] =                                                         \
      (unsigned(*)[ring_buffer_ptr->per_device_data_saved][2])ring_buffer_ptr->ring_buffer[0];

#define INTERFACE_RING_BUFFER_VALID(ring_buffer_ptr, name)                                                             \
  uint8_t(*name)[ring_buffer_ptr->per_device_data_saved][ring_buffer_ptr->buffer_size] =                               \
      (uint8_t(*)[ring_buffer_ptr->per_device_data_saved][ring_buffer_ptr->buffer_size])                               \
          ring_buffer_ptr->ring_buffer[2];

void interface_alloc_ring_buffer(unsigned monitored_dev_count, unsigned per_device_data, unsigned buffer_size,
                                 interface_ring_buffer *ring_buffer);

void interface_free_ring_buffer(interface_ring_buffer *buffer);

inline unsigned interface_ring_buffer_data_stored(const interface_ring_buffer *buff, unsigned device,
                                                  unsigned which_data) {
  INTERFACE_RING_BUFFER_INDICES(buff, indices);
  unsigned start = indices[device][which_data][0];
  unsigned end = indices[device][which_data][1];
  unsigned length = end - start;
  if (end < start) { // Has wrapped around the buffer
    length += buff->buffer_size;
  }
  return length;
}

inline unsigned interface_index_in_ring(const interface_ring_buffer *buff, unsigned device, unsigned which_data,
                                        unsigned index) {
  assert(interface_ring_buffer_data_stored(buff, device, which_data) > index);
  INTERFACE_RING_BUFFER_INDICES(buff, indices);
  unsigned start = indices[device][which_data][0];
  unsigned location = start + index;
  if (location >= buff->buffer_size)
    location -= buff->buffer_size;
  return location;
}

inline unsigned interface_ring_buffer_get(const interface_ring_buffer *buff, unsigned device, unsigned which_data,
                                          unsigned index) {
  INTERFACE_RING_BUFFER_DATA(buff, data);
  unsigned index_in_ring = interface_index_in_ring(buff, device, which_data, index);
  return data[device][which_data][index_in_ring];
}

inline void interface_ring_buffer_push_with_valid(interface_ring_buffer *buff, unsigned device, unsigned which_data,
                                                  unsigned value, uint8_t valid) {
  INTERFACE_RING_BUFFER_INDICES(buff, indices);
  INTERFACE_RING_BUFFER_DATA(buff, data);
  INTERFACE_RING_BUFFER_VALID(buff, valids);
  unsigned start = indices[device][which_data][0];
  unsigned end = indices[device][which_data][1];
  // If ring full, move start index
  data[device][which_data][end] = value;
  valids[device][which_data][end] = valid;
  end++;
  if (end == buff->buffer_size)
    end -= buff->buffer_size;
  if (end == start) {
    start++;
    if (start == buff->buffer_size)
      start -= buff->buffer_size;
  }
  indices[device][which_data][0] = start;
  indices[device][which_data][1] = end;
}

inline void interface_ring_buffer_push(interface_ring_buffer *buff, unsigned device, unsigned which_data,
                                       unsigned value) {
  interface_ring_buffer_push_with_valid(buff, device, which_data, value, 1);
}

// Push a "gap" marker — a slot with valid=0 that plot.c renders as an
// explicit gap (no line/bar) rather than interpolating across it. Used when
// a remote node failed to deliver a fresh sample for this tick.
inline void interface_ring_buffer_push_gap(interface_ring_buffer *buff, unsigned device, unsigned which_data) {
  interface_ring_buffer_push_with_valid(buff, device, which_data, 0, 0);
}

inline uint8_t interface_ring_buffer_get_valid(const interface_ring_buffer *buff, unsigned device,
                                               unsigned which_data, unsigned index) {
  INTERFACE_RING_BUFFER_VALID(buff, valids);
  unsigned index_in_ring = interface_index_in_ring(buff, device, which_data, index);
  return valids[device][which_data][index_in_ring];
}

inline void interface_ring_buffer_pop(interface_ring_buffer *buff, unsigned device, unsigned which_data) {
  INTERFACE_RING_BUFFER_INDICES(buff, indices);
  unsigned start = indices[device][which_data][0];
  unsigned end = indices[device][which_data][1];
  if (start != end) {
    start++;
    if (start == buff->buffer_size)
      start -= buff->buffer_size;
    indices[device][which_data][0] = start;
  }
}

inline void interface_ring_buffer_empty_select(interface_ring_buffer *buff, unsigned device, unsigned which_data) {
  INTERFACE_RING_BUFFER_INDICES(buff, indices);
  indices[device][which_data][0] = 0;
  indices[device][which_data][1] = 0;
}

inline void interface_ring_buffer_empty(interface_ring_buffer *buff, unsigned device) {
  for (unsigned i = 0; i < buff->per_device_data_saved; ++i) {
    interface_ring_buffer_empty_select(buff, device, i);
  }
}

#endif // INTERFACE_RING_BUFFER_H__
