/*
 * Copyright © 2026 Germán Méndez Bravo (Kronuz)
 * Copyright (c) 2015-2019 Dubalu LLC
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

#include "memory_stats.h"

// Portable feature detection (see system.cc) -- <sys/sysctl.h> exists on macOS/BSD but
// not modern glibc Linux; __has_include replaces the host's config.h SYSTEM_HAVE_SYS_SYSCTL_H.
#if defined(__has_include)
#  if __has_include(<sys/sysctl.h>)
#    define SYSTEM_HAVE_SYS_SYSCTL_H 1
#  endif
#endif

#include <algorithm>                // for std::min
#include <charconv>                 // for std::from_chars
#include <optional>                 // for std::optional
#include <string>                   // for std::string
#include <string_view>              // for std::string_view
#include <utility>                  // for std::pair / std::make_pair

#include <errno.h>                  // for errno
#include <sys/param.h>              // for statfs
#include <sys/mount.h>              // for statfs
#ifdef SYSTEM_HAVE_SYS_SYSCTL_H
#include <sys/sysctl.h>             // for xsw_usage, sysctlnametomib, sysctl
#endif
#if defined(__APPLE__)
#include <mach/vm_statistics.h>
#include <mach/mach_types.h>
#include <mach/mach_init.h>
#include <mach/mach_host.h>
#include <mach/mach.h>              // for task_basic_info
#elif defined(__FreeBSD__)
#include <fcntl.h>
#include <sys/user.h>               // for kinfo_proc
#include <unistd.h>                 // for getpagesize, getpid
#elif defined(__linux__)
#include <unistd.h>
#include <ios>
#include <iostream>
#include <fstream>
#include <fcntl.h>                  // for O_RDONLY
#include <sys/sysinfo.h>            // for sysinfo
#include <sys/statvfs.h>            // for statvfs
#include <sys/vfs.h>                // for statfs
#endif

#include "io.hh"                    // for io::open, io::read, io::close (Kronuz/io)

// Logging seam (see system_trace.h) -- no-op by default; error:: appears only in L_* args.
#ifdef SYSTEM_TRACE_HEADER
#  include SYSTEM_TRACE_HEADER
#else
#  include "system_trace.h"
#endif


namespace {

// Past this a cgroup limit is a "no limit" sentinel (v1 reports LONG_MAX rounded to a page).
constexpr uint64_t cgroup_no_limit = uint64_t(1) << 62;

std::string_view trim(std::string_view s)
{
	constexpr std::string_view blanks = " \t\r\n";
	const auto first = s.find_first_not_of(blanks);
	if (first == std::string_view::npos) {
		return {};
	}
	return s.substr(first, s.find_last_not_of(blanks) - first + 1);
}

std::optional<uint64_t> parse_unsigned(std::string_view s)
{
	uint64_t value = 0;
	const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
	if (ec != std::errc{} || end != s.data() + s.size()) {
		return std::nullopt;
	}
	return value;
}

// The value of a "Key:   <n> kB" line of /proc/meminfo, in bytes.
std::optional<uint64_t> meminfo_bytes(std::string_view contents, std::string_view key)
{
	for (size_t pos = 0; pos < contents.size();) {
		auto eol = contents.find('\n', pos);
		auto line = contents.substr(pos, eol == std::string_view::npos ? eol : eol - pos);
		pos = eol == std::string_view::npos ? contents.size() : eol + 1;
		if (line.size() > key.size() && line.substr(0, key.size()) == key && line[key.size()] == ':') {
			auto value = trim(line.substr(key.size() + 1));
			if (value.size() > 3 && value.substr(value.size() - 3) == " kB") {
				value = trim(value.substr(0, value.size() - 3));
				if (auto kib = parse_unsigned(value)) {
					return *kib * 1024;
				}
			}
			return std::nullopt;
		}
	}
	return std::nullopt;
}

}  // namespace


std::optional<uint64_t> parse_cgroup_memory_limit(std::string_view contents)
{
	// A limit of 0 holds no process, so it is no limit either.
	auto limit = parse_unsigned(trim(contents));  // "max" does not parse
	if (!limit || *limit == 0 || *limit >= cgroup_no_limit) {
		return std::nullopt;
	}
	return limit;
}


std::string parse_cgroup_path(std::string_view contents, std::string_view controller)
{
	for (size_t pos = 0; pos < contents.size();) {
		auto eol = contents.find('\n', pos);
		auto line = contents.substr(pos, eol == std::string_view::npos ? eol : eol - pos);
		pos = eol == std::string_view::npos ? contents.size() : eol + 1;
		// "hierarchy:controllers:path"
		auto first = line.find(':');
		auto second = first == std::string_view::npos ? first : line.find(':', first + 1);
		if (second == std::string_view::npos) {
			continue;
		}
		auto hierarchy = line.substr(0, first);
		auto controllers = line.substr(first + 1, second - first - 1);
		bool match = false;
		if (controller.empty()) {
			match = hierarchy == "0" && controllers.empty();
		} else {
			for (size_t at = 0; !match && at <= controllers.size();) {
				auto comma = controllers.find(',', at);
				match = controllers.substr(at, comma == std::string_view::npos ? comma : comma - at) == controller;
				at = comma == std::string_view::npos ? controllers.size() + 1 : comma + 1;
			}
		}
		if (match) {
			return std::string(line.substr(second + 1));
		}
	}
	return {};
}


std::pair<int64_t, int64_t> parse_meminfo_ram(std::string_view contents)
{
	auto total = meminfo_bytes(contents, "MemTotal");
	auto available = meminfo_bytes(contents, "MemAvailable");
	if (!total || !available) {
		return std::make_pair(0, 0);
	}
	const auto free_memory = static_cast<int64_t>(std::min(*available, *total));
	return std::make_pair(static_cast<int64_t>(*total) - free_memory, free_memory);
}


uint64_t sysinfo_bytes(unsigned long totalram, unsigned int mem_unit)
{
	return static_cast<uint64_t>(totalram) * (mem_unit ? mem_unit : 1);
}


uint64_t limit_total_ram(uint64_t physical, std::optional<uint64_t> limit)
{
	return limit ? std::min(physical, *limit) : physical;
}


#if defined(__linux__)
// The whole of a file, if it can be read.
static std::optional<std::string> read_file(const std::string& path)
{
	int fd = io::open(path.c_str(), O_RDONLY);
	if (fd == -1) {
		return std::nullopt;
	}
	std::string contents;
	char buffer[4096];
	ssize_t n;
	while ((n = io::read(fd, buffer, sizeof(buffer))) > 0) {
		contents.append(buffer, static_cast<size_t>(n));
	}
	io::close(fd);
	if (n == -1) {
		return std::nullopt;
	}
	return contents;
}


// The smallest limit in `file` of the cgroup at `path` under `base` and each ancestor up to `base`.
static std::optional<uint64_t> cgroup_limit(const std::string& base, std::string path, const char* file)
{
	std::optional<uint64_t> limit;
	while (!path.empty() && path.back() == '/') {
		path.pop_back();
	}
	for (;;) {
		if (auto contents = read_file(base + path + "/" + file)) {
			if (auto found = parse_cgroup_memory_limit(*contents)) {
				limit = limit ? std::min(*limit, *found) : found;
			}
		}
		auto slash = path.rfind('/');
		if (slash == std::string::npos) {
			return limit;
		}
		path.erase(slash);
	}
}


static std::optional<uint64_t> cgroup_memory_limit()
{
	std::string v2_path, v1_path;
	if (auto self = read_file("/proc/self/cgroup")) {
		v2_path = parse_cgroup_path(*self, "");
		v1_path = parse_cgroup_path(*self, "memory");
	}
	auto v2 = cgroup_limit("/sys/fs/cgroup", v2_path, "memory.max");
	auto v1 = cgroup_limit("/sys/fs/cgroup/memory", v1_path, "memory.limit_in_bytes");
	return v2 && v1 ? std::min(*v2, *v1) : (v2 ? v2 : v1);
}
#endif


std::pair<int64_t, int64_t> get_current_ram()
{
#ifdef __APPLE__
	/* Total ram current in use */
	vm_size_t page_size;
	mach_port_t mach_port;
	mach_msg_type_number_t count;
	vm_statistics64_data_t vm_stats;

	mach_port = mach_host_self();
	count = sizeof(vm_stats) / sizeof(natural_t);
	if (KERN_SUCCESS == host_page_size(mach_port, &page_size) &&
		KERN_SUCCESS == host_statistics64(mach_port, HOST_VM_INFO, (host_info64_t)&vm_stats, &count)) {
		int64_t free_memory = ((int64_t)vm_stats.free_count * (int64_t)page_size);
		int64_t used_memory = ((int64_t)vm_stats.active_count +
							   (int64_t)vm_stats.inactive_count +
							   (int64_t)vm_stats.wire_count) * (int64_t)page_size;
		return std::make_pair(used_memory, free_memory);
	}
#elif defined(__linux__)
	if (auto contents = read_file("/proc/meminfo")) {
		return parse_meminfo_ram(*contents);
	}
	L_ERR("ERROR: Unable to read /proc/meminfo");
#endif
	return std::make_pair(0, 0);
}


uint64_t get_total_virtual_used()
{
	uint64_t total_virtual_used = 0;

#ifdef SYSTEM_HAVE_SYS_SYSCTL_H
#if defined(VM_SWAPUSAGE)
#define _SYSCTL_NAME "vm.swapusage"  // Apple
	int mib[] = {CTL_VM, VM_SWAPUSAGE};
	size_t mib_len = sizeof(mib) / sizeof(int);
#endif
#endif
#ifdef _SYSCTL_NAME
	xsw_usage vmusage = {0, 0, 0, 0, 0u};
	size_t vmusage_len = sizeof(vmusage);
	if (sysctl(mib, mib_len, &vmusage, &vmusage_len, nullptr, 0) < 0) {
		L_ERR("ERROR: Unable to get swap usage: sysctl(" _SYSCTL_NAME "): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_virtual_used = vmusage.xsu_used;
#undef _SYSCTL_NAME
#else
	L_WARNING_ONCE("WARNING: No way of getting swap usage.");
#endif

	return total_virtual_used;
}


uint64_t get_total_ram()
{
	uint64_t total_ram = 0;

#ifdef SYSTEM_HAVE_SYS_SYSCTL_H
#if defined(HW_REALMEM)
#define _SYSCTL_NAME "hw.realmem"  // FreeBSD
	int mib[] = {CTL_HW, HW_REALMEM};
	size_t mib_len = sizeof(mib) / sizeof(int);
#elif defined(HW_MEMSIZE)
#define _SYSCTL_NAME "hw.memsize"  // Apple
	int mib[] = {CTL_HW, HW_MEMSIZE};
	size_t mib_len = sizeof(mib) / sizeof(int);
#endif
#endif
#ifdef _SYSCTL_NAME
	auto total_ram_len = sizeof(total_ram);
	if (sysctl(mib, mib_len, &total_ram, &total_ram_len, nullptr, 0) < 0) {
		L_ERR("ERROR: Unable to get total memory size: sysctl(" _SYSCTL_NAME "): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
#undef _SYSCTL_NAME
#elif defined(__linux__)
	struct sysinfo info;
	if (sysinfo(&info) < 0) {
		L_ERR("ERROR: Unable to get total memory size: sysinfo(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_ram = limit_total_ram(sysinfo_bytes(info.totalram, info.mem_unit), cgroup_memory_limit());
#else
	L_WARNING_ONCE("WARNING: No way of getting total memory size.");
#endif

	return total_ram;
}


uint64_t get_current_memory_by_process(bool resident)
{
	uint64_t current_memory_by_process = 0;
#if defined(__APPLE__)
	struct task_basic_info t_info;
	mach_msg_type_number_t t_info_count = TASK_BASIC_INFO_COUNT;

	if (KERN_SUCCESS != task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t)&t_info, &t_info_count)) {
		return 0;
	}
	if (resident) {
		current_memory_by_process = t_info.resident_size;
	} else {
		current_memory_by_process = t_info.virtual_size;
	}
#elif defined(__linux__)
	using std::ios_base;
	using std::ifstream;
	using std::string;

	// 'file' stat seems to give the most reliable results
	ifstream stat_stream("/proc/self/stat",ios_base::in);

	// dummy vars for leading entries in stat that we don't care about
	string pid, comm, state, ppid, pgrp, session, tty_nr;
	string tpgid, flags, minflt, cminflt, majflt, cmajflt;
	string utime, stime, cutime, cstime, priority, nice;
	string O, itrealvalue, starttime;

	// the two fields we want
	unsigned long vsize;
	long rss;

	stat_stream >> pid >> comm >> state >> ppid >> pgrp >> session >> tty_nr
				>> tpgid >> flags >> minflt >> cminflt >> majflt >> cmajflt
				>> utime >> stime >> cutime >> cstime >> priority >> nice
				>> O >> itrealvalue >> starttime >> vsize >> rss; // don't care about the rest

	stat_stream.close();
	long page_size_kb = sysconf(_SC_PAGE_SIZE); // in case x86-64 is configured to use 2MB pages
	if (resident) {
		current_memory_by_process = rss * page_size_kb;
	} else {
		current_memory_by_process = vsize;
	}
#elif defined(__FreeBSD__)
	struct kinfo_proc info{};
	size_t info_len = sizeof(info);
	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
	if (sysctl(mib, 4, &info, &info_len, nullptr, 0) < 0) {
		L_ERR("ERROR: Unable to get process memory: sysctl(kern.proc.pid): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	current_memory_by_process = resident ? static_cast<uint64_t>(info.ki_rssize) * getpagesize() : static_cast<uint64_t>(info.ki_size);
#else
	L_WARNING_ONCE("WARNING: No way of getting total {} memory size by the process.", resident ? "resident" : "virtual");
#endif
	return current_memory_by_process;
}


uint64_t get_total_virtual_memory()
{
	uint64_t total_virtual_memory = 0;

#ifdef SYSTEM_HAVE_SYS_SYSCTL_H
#if defined(__FreeBSD__)
#define _SYSCTL_NAME "vm.stats.vm.v_page_count"  // FreeBSD
	int mib[CTL_MAXNAME + 2];
	size_t mib_len = sizeof(mib) / sizeof(int);
	if (sysctlnametomib(_SYSCTL_NAME, mib, &mib_len) < 0) {
		L_ERR("ERROR: sysctl(" _SYSCTL_NAME "): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
#endif
#endif
#ifdef _SYSCTL_NAME
	u_int total_pages = 0;  // vm.stats.vm.v_page_count is a u_int
	auto total_pages_len = sizeof(total_pages);
	if (sysctl(mib, mib_len, &total_pages, &total_pages_len, nullptr, 0) < 0) {
		L_ERR("ERROR: Unable to get total virtual memory size: sysctl(" _SYSCTL_NAME "): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_virtual_memory = static_cast<uint64_t>(total_pages) * static_cast<uint64_t>(getpagesize());
#undef _SYSCTL_NAME
#elif defined(__APPLE__)
	struct statfs stats;
	if (0 != statfs("/", &stats)) {
		L_ERR("ERROR: Unable to get total virtual memory size: statfs(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_virtual_memory = (uint64_t)stats.f_bsize * stats.f_bfree;
#elif defined(__linux__)
	struct sysinfo info;
	if (sysinfo(&info) < 0) {
		L_ERR("ERROR: Unable to get total virtual memory size: sysinfo(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_virtual_memory = sysinfo_bytes(info.totalswap, info.mem_unit);  // the swap; a host may have none
#else
	L_WARNING_ONCE("WARNING: No way of getting total virtual memory size.");
#endif

	return total_virtual_memory;
}


uint64_t get_total_inodes()
{
	uint64_t total_inodes = 0;
#if defined(__APPLE__) || defined(__FreeBSD__)
	struct statfs statf;
	if (statfs(".", &statf) < 0) {
		L_ERR("ERROR: Unable to get total inodes statfs(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_inodes = statf.f_files;
#elif defined(__linux__)
	struct statvfs info;
	if (statvfs(".", &info) < 0) {
		L_ERR("ERROR: Unable to get total inodes statvfs(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_inodes = info.f_files;
#else
	L_WARNING_ONCE("WARNING: No way of getting total inodes");
#endif
	return total_inodes;
}


uint64_t get_free_inodes()
{
	uint64_t free_inodes = 0;
#if defined(__APPLE__) || defined(__FreeBSD__)
	struct statfs statf;
	if (statfs(".", &statf) < 0) {
		L_ERR("ERROR: Unable to get free inodes statfs(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	free_inodes = statf.f_ffree;
#elif defined(__linux__)
	struct statvfs info;
	if (statvfs(".", &info) < 0) {
		L_ERR("ERROR: Unable to get free inodes statvfs(): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	free_inodes = info.f_ffree;
#else
	L_WARNING_ONCE("WARNING: No way of getting free inodes");
#endif
	return free_inodes;
}


uint64_t get_total_disk_size()
{
	uint64_t total_disk_size = 0;
#if defined(__APPLE__) || defined(__linux__) || defined(__FreeBSD__)
	struct statfs statf;
	if (statfs(".", &statf) < 0) {
		L_ERR("ERROR: Unable to get total disk size (): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	total_disk_size = statf.f_blocks * statf.f_bsize;
#else
	L_WARNING_ONCE("WARNING: No way of getting total disk size");
#endif
	return total_disk_size;
}

uint64_t get_free_disk_size()
{
	uint64_t free_disk_size = 0;
#if defined(__APPLE__) || defined(__linux__) || defined(__FreeBSD__)
	struct statfs statf;
	if (statfs(".", &statf) < 0) {
		L_ERR("ERROR: Unable to get free disk size (): {} ({}): {}", error::name(errno), errno, error::description(errno));
		return 0;
	}
	free_disk_size = statf.f_bfree * statf.f_bsize;
#else
	L_WARNING_ONCE("WARNING: No way of getting free disk size");
#endif
	return free_disk_size;
}