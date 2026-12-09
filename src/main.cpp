#include <algorithm>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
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

struct Range { uint64_t offset; uint64_t length; bool to_device_end = false; };
struct SlowChunk { uint64_t offset; size_t length; double read_ms; };
struct Options {
    std::string device, log_path;
    std::vector<std::string> range_specs;
    std::vector<Range> ranges;
    uint64_t chunk_size = 1024 * 1024;
    bool immediate_rewrite = false;
    double immediate_threshold_ms = 0;
    bool assume_yes = false;
};

static void usage() {
    std::cout << "SSD Block Refresh (offline raw-device tool)\n"
                 "Usage: ssd-refresh --device PATH [--range START:END] [options]\n"
                 "  Scans selected ranges and reports latency; asks before deferred rewriting\n"
                 "  --chunk-size SIZE      Read chunk size (default 1M; binary K/M/G suffix)\n"
                 "  --log PATH             Opt-in CSV log; keep it on another device\n"
                 "  --immediate-rewrite-ms N  Confirm once, then rewrite each scanned chunk slower than N ms immediately\n"
                 "  -y, --yes              Skip confirmations; retry failures up to 3 times automatically\n"
                 "  --range S:E            Start-inclusive, end-exclusive byte positions; binary K/M/G; repeatable\n"
                 "                         S: scans from S to device end; :E scans from device start to E\n"
                 "                         If omitted, enter comma-separated ranges interactively\n"
                 "Example (Linux): ssd-refresh --device /dev/nvme0n1 --range 1G:2G --chunk-size 1M --immediate-rewrite-ms 100 --log /mnt/usb/ssd-scan.csv\n"
                 "WinPE device path example: \\\\.\\PhysicalDrive1\n"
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

static std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

static Range parse_range(const std::string& spec) {
    const auto colon = spec.find(':');
    if (colon == std::string::npos) throw std::runtime_error("invalid range (expected START:END): " + spec);
    const std::string start_text = trim(spec.substr(0, colon));
    const std::string end_text = trim(spec.substr(colon + 1));
    if (start_text.empty() && end_text.empty()) throw std::runtime_error("range must specify a start or end: " + spec);
    uint64_t start = 0, end = 0;
    if (!start_text.empty() && !parse_size(start_text, start)) throw std::runtime_error("invalid range start: " + spec);
    if (end_text.empty()) return {start, 0, true};
    if (!parse_size(end_text, end) || end <= start) throw std::runtime_error("invalid range end (must be greater than start): " + spec);
    return {start, end - start, false};
}

static void show_progress(const char* label, uint64_t done, uint64_t total) {
    constexpr size_t width = 32;
    const double fraction = total == 0 ? 1.0 : std::min(1.0, static_cast<double>(done) / static_cast<double>(total));
    const size_t filled = static_cast<size_t>(fraction * width);
    std::cout << '\r' << label << " [" << std::string(filled, '#') << std::string(width - filled, '-') << "] "
              << std::setw(3) << static_cast<int>(fraction * 100.0) << "% " << done << '/' << total << " bytes" << std::flush;
}

static bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") { usage(); return false; }
        if (a == "-y" || a == "--yes") { o.assume_yes = true; continue; }
        if (a == "--device" || a == "--range" || a == "--chunk-size" || a == "--log" || a == "--immediate-rewrite-ms") {
            if (++i >= argc) throw std::runtime_error("missing value for " + a);
            if (a == "--device") o.device = argv[i];
            else if (a == "--range") o.range_specs.emplace_back(argv[i]);
            else if (a == "--log") o.log_path = argv[i];
            else if (a == "--chunk-size") {
                if (!parse_size(argv[i], o.chunk_size)) throw std::runtime_error("invalid chunk size");
            } else if (a == "--immediate-rewrite-ms") {
                size_t used = 0;
                try { o.immediate_threshold_ms = std::stod(argv[i], &used); }
                catch (...) { throw std::runtime_error("invalid immediate rewrite threshold"); }
                if (used != std::string(argv[i]).size() || !std::isfinite(o.immediate_threshold_ms) || o.immediate_threshold_ms < 0)
                    throw std::runtime_error("immediate rewrite threshold must be a non-negative number");
                o.immediate_rewrite = true;
            }
        } else throw std::runtime_error("unknown option: " + a);
    }
    if (o.device.empty()) throw std::runtime_error("--device is required");
    if (o.range_specs.empty()) {
        std::cout << "Enter scan ranges as START:END (end-exclusive, binary K/M/G units), comma-separated for multiple ranges: ";
        std::string input;
        if (!std::getline(std::cin, input) || trim(input).empty()) throw std::runtime_error("at least one scan range is required");
        std::stringstream ss(input);
        std::string spec;
        while (std::getline(ss, spec, ',')) o.ranges.push_back(parse_range(trim(spec)));
    } else {
        for (const auto& spec : o.range_specs) o.ranges.push_back(parse_range(spec));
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
    std::string last_write_stage;
    uint32_t last_write_error = 0;
    std::string last_read_stage;
    uint32_t last_read_error = 0;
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
        last_read_stage.clear();
        last_read_error = 0;
#ifdef _WIN32
        LARGE_INTEGER pos{}; pos.QuadPart = static_cast<LONGLONG>(off);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
            last_read_stage = "SetFilePointerEx"; last_read_error = GetLastError(); return false;
        }
        DWORD n = 0;
        if (!ReadFile(h, buf, static_cast<DWORD>(len), &n, nullptr)) {
            last_read_stage = "ReadFile"; last_read_error = GetLastError(); return false;
        }
        if (n != len) { last_read_stage = "ReadFile(short read)"; last_read_error = ERROR_READ_FAULT; return false; }
        return true;
#else
        size_t done = 0;
        while (done < len) {
            ssize_t n = pread(fd, static_cast<char*>(buf) + done, len - done, static_cast<off_t>(off + done));
            if (n <= 0) { last_read_stage = "pread"; last_read_error = static_cast<uint32_t>(errno); return false; }
            done += static_cast<size_t>(n);
        }
        return true;
#endif
    }
    bool write_at(uint64_t off, const void* buf, size_t len) {
        last_write_stage.clear();
        last_write_error = 0;
#ifdef _WIN32
        LARGE_INTEGER pos{}; pos.QuadPart = static_cast<LONGLONG>(off);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
            last_write_stage = "SetFilePointerEx";
            last_write_error = GetLastError();
            return false;
        }
        DWORD n = 0;
        if (!WriteFile(h, buf, static_cast<DWORD>(len), &n, nullptr)) {
            last_write_stage = "WriteFile";
            last_write_error = GetLastError();
            return false;
        }
        if (n != len) {
            last_write_stage = "WriteFile(short write)";
            last_write_error = ERROR_WRITE_FAULT;
            return false;
        }
        if (!FlushFileBuffers(h)) {
            last_write_stage = "FlushFileBuffers";
            last_write_error = GetLastError();
            return false;
        }
        return true;
#else
        size_t done = 0;
        while (done < len) {
            ssize_t n = pwrite(fd, static_cast<const char*>(buf) + done, len - done, static_cast<off_t>(off + done));
            if (n <= 0) { last_write_stage = "pwrite"; last_write_error = static_cast<uint32_t>(errno); return false; }
            done += static_cast<size_t>(n);
        }
        if (fsync(fd) != 0) { last_write_stage = "fsync"; last_write_error = static_cast<uint32_t>(errno); return false; }
        return true;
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
        uint64_t total_scan = 0;
        for (auto& r : o.ranges) {
            if (r.to_device_end) {
                if (r.offset >= dev.size) throw std::runtime_error("range start must be before device end");
                r.length = dev.size - r.offset;
            }
            if (r.offset % dev.sector || r.length % dev.sector || r.offset > dev.size || r.length > dev.size - r.offset)
                throw std::runtime_error("range must be sector-aligned and fully within device capacity");
            if (r.length > std::numeric_limits<uint64_t>::max() - total_scan)
                throw std::runtime_error("total scan size overflows");
            total_scan += r.length;
        }
        if (o.immediate_rewrite) {
            std::cout << "WARNING: immediate rewrite mode will write each successfully read chunk slower than "
                      << o.immediate_threshold_ms << " ms during scanning of " << o.device
                      << ". Ensure the target is offline and backed up.\n";
            if (!o.assume_yes) {
                std::cout << "Type YES to continue: " << std::flush;
                std::string confirm;
                std::getline(std::cin, confirm);
                if (confirm != "YES") { std::cout << "Scan cancelled.\n"; return 0; }
            }
        }
        std::ofstream log;
        if (!o.log_path.empty()) { log.open(o.log_path, std::ios::app); if (!log) throw std::runtime_error("cannot open log path"); log << "offset,length,read_ms,slow,rewritten,verified,write_stage,write_error_code\n"; }
        if (o.chunk_size > std::numeric_limits<size_t>::max()) throw std::runtime_error("chunk size is too large for this platform");
        const size_t io_chunk = static_cast<size_t>(o.chunk_size);
        void* raw = nullptr;
        void* verify = nullptr;
#ifdef _WIN32
        raw = VirtualAlloc(nullptr, io_chunk + dev.alignment, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        verify = VirtualAlloc(nullptr, io_chunk + dev.alignment, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
        if (posix_memalign(&raw, dev.alignment, io_chunk + dev.alignment) != 0) raw = nullptr;
        if (posix_memalign(&verify, dev.alignment, io_chunk + dev.alignment) != 0) verify = nullptr;
#endif
        if (!raw || !verify) throw std::runtime_error("aligned buffer allocation failed");
        auto free_buffer = [&]() {
#ifdef _WIN32
            VirtualFree(raw, 0, MEM_RELEASE);
            VirtualFree(verify, 0, MEM_RELEASE);
#else
            free(raw);
            free(verify);
#endif
        };
        uint64_t retries = 0;
        auto rewrite_one = [&](const SlowChunk& c, bool use_scanned_data) {
            uint64_t chunk_retries = 0;
            for (;;) {
                // Immediate mode can write the data already read into raw during the scan.
                const bool source_read = use_scanned_data || dev.read_at(c.offset, raw, c.length);
                const bool written = source_read && dev.write_at(c.offset, raw, c.length);
                const bool verify_read = written && dev.read_at(c.offset, verify, c.length);
                const bool verified = verify_read && std::memcmp(raw, verify, c.length) == 0;
                if (source_read && written && verified) {
                    if (log) log << c.offset << ',' << c.length << ',' << c.read_ms << ",1,1,1,,0\n";
                    return true;
                }
                std::string stage;
                uint32_t error_code = 0;
                if (!source_read) { stage = dev.last_read_stage; error_code = dev.last_read_error; }
                else if (!written) { stage = dev.last_write_stage; error_code = dev.last_write_error; }
                else if (!verify_read) { stage = "verify/" + dev.last_read_stage; error_code = dev.last_read_error; }
                else stage = "verify/data_mismatch";
                std::cerr << "CHUNK_FAILURE offset=" << c.offset << " length=" << c.length
                          << " stage=" << stage << " error_code=" << error_code << "\n";
                if (log) log << c.offset << ',' << c.length << ',' << c.read_ms << ",1," << written << ',' << verified
                             << ',' << stage << ',' << error_code << '\n';
                if (o.assume_yes) {
                    if (chunk_retries >= 3) {
                        std::cerr << "Automatic retry limit reached for this chunk.\n";
                        return false;
                    }
                    ++chunk_retries;
                    ++retries;
                    std::cout << "Auto-retrying failed chunk (" << chunk_retries << "/3).\n";
                    continue;
                }
                std::cout << "Retry this chunk? [y/N]: " << std::flush;
                std::string answer;
                std::getline(std::cin, answer);
                if (answer.empty() || (answer[0] != 'y' && answer[0] != 'Y')) return false;
                ++retries;
            }
        };
        uint64_t scanned = 0, success_chunks = 0, read_errors = 0;
        std::vector<SlowChunk> chunks;
        std::vector<double> read_latencies;
        uint64_t immediate_candidates = 0, immediate_rewritten = 0;
        bool stop_scan = false;
        for (const auto& r : o.ranges) {
            for (uint64_t off = r.offset; off < r.offset + r.length && !stop_scan;) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(io_chunk, r.offset + r.length - off));
                const auto t0 = std::chrono::steady_clock::now();
                const bool ok = dev.read_at(off, raw, n);
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                if (!ok) {
                    ++read_errors;
                    std::cerr << "\nREAD_ERROR offset=" << off << " length=" << n << "\n";
                    if (log) log << off << ',' << n << ',' << ms << ",error,0,0,,0\n";
                    off += n; scanned += n; show_progress("Scan   ", scanned, total_scan); continue;
                }
                ++success_chunks;
                const bool immediate_candidate = o.immediate_rewrite && ms > o.immediate_threshold_ms;
                if (!o.immediate_rewrite) chunks.push_back({off, n, ms});
                read_latencies.push_back(ms);
                if (log) log << off << ',' << n << ',' << ms << ',' << immediate_candidate << ",0,0,,0\n";
                off += n; scanned += n; show_progress("Scan   ", scanned, total_scan);
                if (immediate_candidate) {
                    ++immediate_candidates;
                    std::cout << "\nIMMEDIATE_REWRITE offset=" << (off - n) << " length=" << n << " read_ms=" << ms << "\n";
                    if (rewrite_one({off - n, n, ms}, true)) ++immediate_rewritten;
                    else { stop_scan = true; break; }
                }
            }
        }
        uint64_t bin_ms = 20;
        std::map<uint64_t, uint64_t> histogram;
        for (;;) {
            histogram.clear();
            for (double ms : read_latencies) ++histogram[static_cast<uint64_t>(ms / static_cast<double>(bin_ms))];
            if (histogram.size() >= 10 || bin_ms == 1) break;
            --bin_ms;
        }
        std::cout << "\nRead latency histogram (" << bin_ms << " ms bins; successful chunks):\n";
        for (const auto& entry : histogram) {
            const uint64_t lower = entry.first * bin_ms;
            std::cout << '[' << lower << ',' << lower + bin_ms << ") ms: " << entry.second << " chunks\n";
        }
        if (histogram.size() < 10) std::cout << "Only " << histogram.size() << " populated bins are possible at the 1 ms minimum.\n";
        std::cout << "Successful chunks: " << success_chunks << "; read errors: " << read_errors << ".\n";
        std::cout << (stop_scan ? "Scan stopped after rewrite error. " : "Done. ") << "Scanned " << scanned << " bytes.\n";
        if (o.immediate_rewrite) {
            std::cout << "Immediate rewrite threshold: " << o.immediate_threshold_ms << " ms; candidates: "
                      << immediate_candidates << "; successfully rewritten and verified: " << immediate_rewritten
                      << "; retries: " << retries << ".\n";
        } else {
            std::cout << "Enter rewrite threshold in milliseconds (chunks slower than this are candidates): ";
            std::string input;
            std::getline(std::cin, input);
            size_t used = 0;
            double threshold = 0;
            try { threshold = std::stod(input, &used); } catch (...) { free_buffer(); throw std::runtime_error("invalid threshold; no writes performed"); }
            if (used != input.size() || !std::isfinite(threshold) || threshold < 0) { free_buffer(); throw std::runtime_error("threshold must be a non-negative number; no writes performed"); }
            std::vector<const SlowChunk*> selected;
            for (const auto& c : chunks) if (c.read_ms > threshold) selected.push_back(&c);
            if (selected.empty()) {
                std::cout << "No successfully read chunks exceed the threshold; nothing to rewrite.\n";
                free_buffer();
                return 0;
            }
            std::cout << selected.size() << " chunks exceed " << threshold << " ms.";
            if (!o.assume_yes) {
                std::cout << " Rewrite them? Type YES to continue: " << std::flush;
                std::string confirm;
                std::getline(std::cin, confirm);
                if (confirm != "YES") { free_buffer(); std::cout << "Rewrite cancelled.\n"; return 0; }
            } else std::cout << " Auto-confirmed by --yes.\n";
            uint64_t total_rewrite = 0;
            for (const SlowChunk* c : selected) total_rewrite += c->length;
            uint64_t rewritten = 0;
            size_t index = 0;
            bool aborted = false;
            while (index < selected.size()) {
                const SlowChunk* c = selected[index];
                if (!rewrite_one(*c, false)) { aborted = true; break; }
                rewritten += c->length;
                ++index;
                show_progress("Rewrite", rewritten, total_rewrite);
            }
            std::cout << "\nRewrite " << (aborted ? "stopped" : "complete") << ": " << index << '/' << selected.size()
                      << " chunks verified; retries: " << retries << ".\n";
        }
        free_buffer();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        usage();
        return 2;
    }
}
