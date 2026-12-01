/*
 * Copyright © 2026 Germán Méndez Bravo (Kronuz)
 * Copyright (c) 2015-2018 Dubalu LLC
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#pragma once

#include <cstdint>      // for int64_t, uint64_t
#include <optional>     // for std::optional
#include <string>       // for std::string
#include <string_view>  // for std::string_view
#include <utility>      // for std::pair


#ifdef __APPLE__
uint64_t get_total_virtual_used();
#endif


// (used, free) bytes of physical memory; (0, 0) where it cannot be read.
// Linux: (MemTotal - MemAvailable, MemAvailable) of /proc/meminfo.
std::pair<int64_t, int64_t> get_current_ram();

// Bytes of memory the process can use: physical memory, and on Linux the smaller of that and
// the cgroup limit (v2 memory.max, v1 memory.limit_in_bytes).
uint64_t get_total_ram();

// The Linux readers' pure halves, over file contents, so they are testable anywhere.

// The limit in a cgroup memory file ("max" and v1's near-2^63 sentinel mean none).
std::optional<uint64_t> parse_cgroup_memory_limit(std::string_view contents);

// The path of the cgroup in /proc/self/cgroup: v2's "0::" line when controller is empty, else the
// v1 line listing that controller; empty if there is none.
std::string parse_cgroup_path(std::string_view contents, std::string_view controller);

// (MemTotal - MemAvailable, MemAvailable) in bytes of /proc/meminfo; (0, 0) if either is missing.
std::pair<int64_t, int64_t> parse_meminfo_ram(std::string_view contents);

// sysinfo's totalram counts in units of mem_unit bytes.
uint64_t sysinfo_bytes(unsigned long totalram, unsigned int mem_unit);

// The smaller of physical memory and the limit, if any.
uint64_t limit_total_ram(uint64_t physical, std::optional<uint64_t> limit);


uint64_t get_current_memory_by_process(bool resident=true);
uint64_t get_total_virtual_memory();
uint64_t get_total_inodes();
uint64_t get_free_inodes();
uint64_t get_total_disk_size();
uint64_t get_free_disk_size();
