// ctest for system: the probes query the real machine, so we assert plausible,
// self-consistent results (positive totals, free <= total, non-empty strings) rather
// than exact values. Built with default (no-op) logging, proving the io/strings deps
// are the only ones.

#include "system.hh"
#include "memory_stats.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <optional>
#include <string>
#include <unistd.h>
#ifdef __linux__
#include <sys/sysinfo.h>
#endif
#include <utility>
#include <vector>

static int failures = 0;
#define CHECK(cond)                                                              \
	do {                                                                         \
		if (!(cond)) {                                                           \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			++failures;                                                          \
		}                                                                        \
	} while (0)

// The oracle: probe every descriptor with fcntl, up to a cap far above what the test opens.
static std::size_t scan_open_files() {
	std::size_t cnt = 0;
	const std::size_t top = std::min<std::size_t>(get_max_files_per_proc(), 4096);
	for (std::size_t fd = 0; fd < top; ++fd) {
		if (::fcntl(static_cast<int>(fd), F_GETFD) != -1) {
			++cnt;
		}
	}
	return cnt;
}

static void test_open_files_count() {
	constexpr std::size_t N = 17;
	const std::size_t base = get_open_files_per_proc();
	CHECK(base == scan_open_files());                            // the listing agrees with the poll-free oracle

	std::vector<int> fds;
	for (std::size_t i = 0; i < N; ++i) {
		fds.push_back(::open("/dev/null", O_RDONLY));
		CHECK(fds.back() >= 0);
		CHECK(get_open_files_per_proc() == base + i + 1);        // exactly one more per open
	}
	CHECK(get_open_files_per_proc() == scan_open_files());

	for (std::size_t i = 0; i < N; ++i) {
		::close(fds[i]);
		CHECK(get_open_files_per_proc() == base + N - i - 1);    // and exactly one less per close
	}
	CHECK(get_open_files_per_proc() == base);

	// The highest descriptor counts too, even far above the rest.
	if (get_max_files_per_proc() > 2048) {
		const int high = ::dup2(0, 2000);
		CHECK(high == 2000);
		CHECK(get_open_files_per_proc() == base + 1);
		::close(high);
		CHECK(get_open_files_per_proc() == base);
	}
}

// The system-wide readers leave no descriptor open (Linux reads them from /proc/sys/fs/file-nr).
static void test_system_wide_readers_close() {
	const std::size_t base = scan_open_files();
	CHECK(get_open_files_system_wide() > 0);
	CHECK(scan_open_files() == base);
	CHECK(get_max_files_system_wide() > 0);
	CHECK(scan_open_files() == base);
}

// The Linux readers' pure halves, fed fixture contents: exact values on every platform.
static void test_cgroup_memory_limit() {
	constexpr uint64_t GiB = uint64_t(1) << 30;
	CHECK(parse_cgroup_memory_limit("2147483648\n") == 2 * GiB);                 // v2 memory.max, a number
	CHECK(parse_cgroup_memory_limit("max\n") == std::nullopt);                  // v2, no limit
	CHECK(parse_cgroup_memory_limit("536870912\n") == GiB / 2);                 // v1 memory.limit_in_bytes, a number
	CHECK(parse_cgroup_memory_limit("9223372036854771712\n") == std::nullopt);  // v1's no-limit sentinel
	CHECK(parse_cgroup_memory_limit("") == std::nullopt);                        // no cgroup file at all
	CHECK(parse_cgroup_memory_limit("garbage\n") == std::nullopt);
	CHECK(parse_cgroup_memory_limit("0\n") == std::nullopt);

	CHECK(limit_total_ram(64 * GiB, 2 * GiB) == 2 * GiB);                        // the limit is below physical memory
	CHECK(limit_total_ram(1 * GiB, 2 * GiB) == 1 * GiB);                         // physical memory is below the limit
	CHECK(limit_total_ram(64 * GiB, std::nullopt) == 64 * GiB);
	CHECK(limit_total_ram(64 * GiB, parse_cgroup_memory_limit("max\n")) == 64 * GiB);
	CHECK(limit_total_ram(64 * GiB, parse_cgroup_memory_limit("2147483648\n")) == 2 * GiB);

	CHECK(sysinfo_bytes(4194304, 4096) == 16 * GiB);                             // totalram counts in mem_unit bytes
	CHECK(sysinfo_bytes(16 * GiB, 1) == 16 * GiB);
	CHECK(sysinfo_bytes(1000, 0) == 1000);                                       // a zero mem_unit is one byte
}

static void test_cgroup_path() {
	const std::string v2 = "0::/system.slice/xapiand.service\n";
	const std::string v1 = "12:memory:/docker/abc\n11:cpu,cpuacct:/docker/abc\n1:name=systemd:/docker/abc\n";
	const std::string hybrid = "5:cpu,memory:/a/b\n0::/unified\n";
	CHECK(parse_cgroup_path(v2, "") == "/system.slice/xapiand.service");
	CHECK(parse_cgroup_path(v2, "memory") == "");
	CHECK(parse_cgroup_path(v1, "memory") == "/docker/abc");
	CHECK(parse_cgroup_path(v1, "") == "");
	CHECK(parse_cgroup_path(hybrid, "memory") == "/a/b");                        // memory among several controllers
	CHECK(parse_cgroup_path(hybrid, "") == "/unified");
	CHECK(parse_cgroup_path("", "") == "");
	CHECK(parse_cgroup_path("0::/", "") == "/");
}

static void test_meminfo() {
	const std::string meminfo =
		"MemTotal:       16384000 kB\n"
		"MemFree:         1000000 kB\n"
		"MemAvailable:    6384000 kB\n"
		"Buffers:          100000 kB\n"
		"HugePages_Total:       0\n";
	const auto [used, free] = parse_meminfo_ram(meminfo);
	CHECK(used == int64_t(10000000) * 1024);                                     // MemTotal - MemAvailable
	CHECK(free == int64_t(6384000) * 1024);                                      // MemAvailable
	CHECK(parse_meminfo_ram("MemTotal: 1024 kB\nMemFree: 1 kB\n") == std::make_pair(int64_t(0), int64_t(0)));  // no MemAvailable
	CHECK(parse_meminfo_ram("MemAvailable: 1024 kB\n") == std::make_pair(int64_t(0), int64_t(0)));              // no MemTotal
	CHECK(parse_meminfo_ram("") == std::make_pair(int64_t(0), int64_t(0)));
	CHECK(parse_meminfo_ram("MemTotal: 100 kB\nMemAvailable: 200 kB\n") == std::make_pair(int64_t(0), int64_t(100) * 1024));  // clamped
	CHECK(parse_meminfo_ram("MemTotal: 100 kB\nMemAvailable: 40 kB") == std::make_pair(int64_t(60) * 1024, int64_t(40) * 1024));  // no final newline
	CHECK(parse_meminfo_ram("SwapMemTotal: 1 kB\nMemTotal:  8 kB\nMemAvailable:  2 kB\n") == std::make_pair(int64_t(6) * 1024, int64_t(2) * 1024));  // a key is its whole name
}

int main() {
	// --- system.hh: file-descriptor + platform introspection ---
	CHECK(get_max_files_per_proc() > 0);
	CHECK(get_open_files_per_proc() >= 1);                       // at least stdin/out/err
	CHECK(get_open_files_per_proc() <= get_max_files_per_proc());
	test_open_files_count();
	test_system_wide_readers_close();
	CHECK(!check_compiler().empty());
	CHECK(!check_OS().empty());
	CHECK(!check_architecture().empty());

	// --- memory_stats.h: memory + disk introspection ---
	test_cgroup_memory_limit();
	test_cgroup_path();
	test_meminfo();
	CHECK(get_total_ram() > 0);
#if defined(__APPLE__) || defined(__linux__)
	const auto [used_ram, free_ram] = get_current_ram();         // the running platform reports memory in use
	CHECK(used_ram > 0);
	CHECK(free_ram > 0);
#endif
#ifdef __linux__
	struct sysinfo info;                                         // the limit only lowers the host's physical memory
	CHECK(::sysinfo(&info) == 0);
	CHECK(get_total_ram() <= sysinfo_bytes(info.totalram, info.mem_unit));
#endif
	CHECK(get_current_memory_by_process() > 0);
#ifdef __linux__
	CHECK(get_total_virtual_memory() == sysinfo_bytes(info.totalswap, info.mem_unit));  // the swap: 0 with none
#else
	CHECK(get_total_virtual_memory() > 0);
#endif

	uint64_t total_disk = get_total_disk_size();
	uint64_t free_disk = get_free_disk_size();
	CHECK(total_disk > 0);
	CHECK(free_disk <= total_disk);                              // free never exceeds total

	uint64_t total_inodes = get_total_inodes();
	uint64_t free_inodes = get_free_inodes();
	CHECK(free_inodes <= total_inodes);

	if (failures != 0) {
		std::fprintf(stderr, "%d check(s) failed\n", failures);
		return EXIT_FAILURE;
	}
	std::puts("all system tests passed");
	return EXIT_SUCCESS;
}
