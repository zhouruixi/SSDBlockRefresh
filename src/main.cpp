#include <algorithm>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <map>
#include <stdexcept>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#endif

struct Range { uint64_t offset; uint64_t length; };
struct Options {
    std::string device, log_path;
    std::vector<std::string> range_specs;
    std::vector<Range> ranges;
    bool scan = false, rewrite = false;
    double threshold_ms = 50.0;
    bool threshold_set = false;
    uint64_t chunk_size = 1024 * 1024;
};

static void usage() {
    std::cout << "SSD Block Refresh (offline raw-device tool)\n"
                 "Usage: ssd-refresh --device PATH --range OFFSET:LENGTH [options]\n"
                 "  --scan                 Read selected ranges and report slow chunks\n"
                 "  --rewrite              Write back slow chunks (requires --scan and --threshold-ms)\n"
                 "  --threshold-ms N       In rewrite mode, refresh chunks slower than N milliseconds\n"
                 "  --chunk-size SIZE      Read chunk size (default 1M; binary K/M/G suffix)\n"
                 "  --log PATH             Opt-in CSV log; keep it on another device\n"
                 "  --range O:L            Byte range; binary K/M/G suffixes; repeatable\n"
                 "  --help                 Show this help\n";
}

static bool parse_size(std::string s, uint64_t& out) {
    if (s.empty()) return false;
    uint64_t mul = 1;
    const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(s.back())));
    if (c == 'K' || c == 'M' || c == 'G') {
        mul = c == 'K' ? 1024ULL : (c == 'M' ? 1024ULL * 1024ULL : 1024ULL * 1024ULL * 1024ULL);
        s.pop_back();
    }
    if (s.empty()) return false;
    try {
        size_t used = 0;
        const unsigned long long n = std::stoull(s, &used, 10);
        if (used != s.size() || n > std::numeric_limits<uint64_t>::max() / mul) return false;
        out = static_cast<uint64_t>(n) * mul;
        return true;
    } catch (...) { return false; }
}

static bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") { usage(); return false; }
        if (a == "--scan") o.scan = true;
        else if (a == "--rewrite") o.rewrite = true;
        else if (a == "--device" || a == "--range" || a == "--threshold-ms" || a == "--chunk-size" || a == "--log") {
            if (++i >= argc) throw std::runtime_error("missing value for " + a);
            if (a == "--device") o.device = argv[i];
            else if (a == "--range") o.range_specs.emplace_back(argv[i]);
            else if (a == "--log") o.log_path = argv[i];
            else if (a == "--chunk-size") {
                if (!parse_size(argv[i], o.chunk_size)) throw std::runtime_error("invalid chunk size");
            } else { o.threshold_ms = std::stod(argv[i]); o.threshold_set = true; }
        } else throw std::runtime_error("unknown option: " + a);
    }
    if (o.device.empty() || o.range_specs.empty()) throw std::runtime_error("--device and at least one --range are required");
    if (!o.scan) throw std::runtime_error("--scan must be explicitly specified");
    if (o.rewrite && !o.threshold_set) throw std::runtime_error("--rewrite requires an explicit --threshold-ms N");
    if (o.threshold_ms <= 0) throw std::runtime_error("threshold must be positive");
    for (const auto& spec : o.range_specs) {
        const auto colon = spec.find(':');
        uint64_t off = 0, len = 0;
        if (colon == std::string::npos || !parse_size(spec.substr(0, colon), off) || !parse_size(spec.substr(colon + 1), len) || len == 0)
            throw std::runtime_error("invalid range (expected OFFSET:LENGTH): " + spec);
        o.ranges.push_back({off, len});
    }
    return true;
}

struct Device {
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    uint64_t size = 0;
    uint32_t sector = 512;
    size_t alignment = 4096;
    ~Device() {
#ifdef _WIN32
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
#else
        if (fd >= 0) close(fd);
#endif
    }
    bool open_device(const std::string& path) {
#ifdef _WIN32
        h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        GET_LENGTH_INFORMATION li{};
        DWORD got = 0;
        if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &li, sizeof(li), &got, nullptr)) return false;
        size = static_cast<uint64_t>(li.Length.QuadPart);
        STORAGE_PROPERTY_QUERY q{}; q.PropertyId = StorageAccessAlignmentProperty; q.QueryType = PropertyStandardQuery;
        STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR d{};
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &d, sizeof(d), &got, nullptr)) {
            if (d.BytesPerLogicalSector) sector = d.BytesPerLogicalSector;
            if (d.BytesPerPhysicalSector) alignment = std::max<size_t>(4096, d.BytesPerPhysicalSector);
        }
#else
        fd = ::open(path.c_str(), O_RDWR | O_DIRECT | O_SYNC);
        if (fd < 0) return false;
        unsigned long long bytes = 0;
        if (ioctl(fd, BLKGETSIZE64, &bytes) != 0) return false;
        size = bytes;
        int ss = 0;
        if (ioctl(fd, BLKSSZGET, &ss) == 0 && ss > 0) sector = static_cast<uint32_t>(ss);
        alignment = std::max<size_t>(4096, sector);
        struct stat st{};
        if (fstat(fd, &st) != 0) return false;
        std::ifstream mounts("/proc/self/mounts");
        std::string src, mnt, type, opts; int dump, pass;
        while (mounts >> src >> mnt >> type >> opts >> dump >> pass) {
            struct stat ms{};
            if (stat(src.c_str(), &ms) == 0 && S_ISBLK(ms.st_mode) && major(ms.st_rdev) == major(st.st_rdev) && minor(ms.st_rdev) == minor(st.st_rdev)) {
                std::cerr << "Refusing mounted block device (" << mnt << "). Unmount it first.\n"; return false;
            }
        }
#endif
        return true;
    }
    bool read_at(uint64_t off, void* buf, size_t len) {
#ifdef _WIN32
        LARGE_INTEGER pos{}; pos.QuadPart = static_cast<LONGLONG>(off);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) return false;
        DWORD n = 0; return ReadFile(h, buf, static_cast<DWORD>(len), &n, nullptr) && n == len;
#else
        size_t done = 0;
        while (done < len) { ssize_t n = pread(fd, static_cast<char*>(buf) + done, len - done, static_cast<off_t>(off + done)); if (n <= 0) return false; done += static_cast<size_t>(n); }
        return true;
#endif
    }
    bool write_at(uint64_t off, const void* buf, size_t len) {
#ifdef _WIN32
        LARGE_INTEGER pos{}; pos.QuadPart = static_cast<LONGLONG>(off);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) return false;
        DWORD n = 0; return WriteFile(h, buf, static_cast<DWORD>(len), &n, nullptr) && n == len && FlushFileBuffers(h);
#else
        size_t done = 0;
        while (done < len) { ssize_t n = pwrite(fd, static_cast<const char*>(buf) + done, len - done, static_cast<off_t>(off + done)); if (n <= 0) return false; done += static_cast<size_t>(n); }
        return fsync(fd) == 0;
#endif
    }
};

int main(int argc, char** argv) {
    try {
        Options o;
        if (!parse_args(argc, argv, o)) return 0;
        Device dev;
        if (!dev.open_device(o.device)) throw std::runtime_error("cannot open/query device or device is mounted");
        if (o.chunk_size == 0 || o.chunk_size % dev.sector != 0)
            throw std::runtime_error("chunk size must be a positive multiple of the device logical sector size");
        for (const auto& r : o.ranges) {
            if (r.offset % dev.sector || r.length % dev.sector || r.offset > dev.size || r.length > dev.size - r.offset)
                throw std::runtime_error("range must be sector-aligned and fully within device capacity");
        }
        if (o.rewrite) {
            std::cerr << "WARNING: raw device writes enabled for the explicitly selected ranges. Ensure a verified backup exists.\n";
            std::cerr << "Type the exact device path to continue: ";
            std::string confirm; std::getline(std::cin, confirm);
            if (confirm != o.device) throw std::runtime_error("confirmation did not match; no writes performed");
        }
        std::ofstream log;
        if (!o.log_path.empty()) { log.open(o.log_path, std::ios::app); if (!log) throw std::runtime_error("cannot open log path"); log << "offset,length,read_ms,slow,rewritten,verified\n"; }
        if (o.chunk_size > std::numeric_limits<size_t>::max()) throw std::runtime_error("chunk size is too large for this platform");
        const size_t io_chunk = static_cast<size_t>(o.chunk_size);
        void* raw = nullptr;
#ifdef _WIN32
        raw = VirtualAlloc(nullptr, io_chunk + dev.alignment, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
        if (posix_memalign(&raw, dev.alignment, io_chunk + dev.alignment) != 0) raw = nullptr;
#endif
        if (!raw) throw std::runtime_error("aligned buffer allocation failed");
        auto free_buffer = [&]() {
#ifdef _WIN32
            VirtualFree(raw, 0, MEM_RELEASE);
#else
            free(raw);
#endif
        };
        uint64_t scanned = 0, success_chunks = 0, read_errors = 0;
        std::map<uint64_t, uint64_t> histogram;
        for (const auto& r : o.ranges) {
            for (uint64_t off = r.offset; off < r.offset + r.length;) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(io_chunk, r.offset + r.length - off));
                const auto t0 = std::chrono::steady_clock::now();
                const bool ok = dev.read_at(off, raw, n);
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (!ok) { ++read_errors; std::cerr << "READ_ERROR offset=" << off << " length=" << n << "\n"; if (log) log << off << ',' << n << ',' << ms << ",error,0,0\n"; off += n; continue; }
                ++success_chunks;
                const uint64_t bucket = static_cast<uint64_t>(ms / 20.0);
                ++histogram[bucket];
                const bool slow = o.rewrite && ms > o.threshold_ms;
                bool written = false, verified = false;
                if (slow) std::cout << "SLOW offset=" << off << " length=" << n << " read_ms=" << ms << "\n";
                if (slow && o.rewrite) {
                    written = dev.write_at(off, raw, n);
                    if (written) {
                        std::vector<unsigned char> check(n);
                        if (dev.read_at(off, check.data(), n)) verified = std::memcmp(raw, check.data(), n) == 0;
                    }
                    std::cout << "REFRESH offset=" << off << " written=" << written << " verified=" << verified << "\n";
                }
                if (log) log << off << ',' << n << ',' << ms << ',' << (slow ? 1 : 0) << ',' << written << ',' << verified << '\n';
                off += n; scanned += n;
            }
        }
        free_buffer();
        std::cout << "\nRead latency histogram (20 ms bins; successful chunks):\n";
        for (const auto& entry : histogram) {
            const uint64_t lower = entry.first * 20;
            std::cout << '[' << lower << ',' << lower + 20 << ") ms: " << entry.second << " chunks\n";
        }
        std::cout << "Successful chunks: " << success_chunks << "; read errors: " << read_errors << ".\n";
        if (o.rewrite) std::cout << "Rewrite cutoff: > " << o.threshold_ms << " ms.\n";
        std::cout << "Done. Scanned " << scanned << " bytes.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        usage();
        return 2;
    }
}
