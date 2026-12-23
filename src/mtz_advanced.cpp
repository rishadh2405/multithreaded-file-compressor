// mtz - multithreaded block-based file compressor (LZSS) with CRC32 integrity checks.
// Build: g++ -std=c++17 -O2 -pthread mtz.cpp -o mtz
// Usage: ./mtz compress   <in> <out> [-t threads] [-b blockKB]
//        ./mtz decompress <in> <out> [-t threads]

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------- Thread pool
class ThreadPool {
public:
    explicit ThreadPool(size_t n) {
        for (size_t i = 0; i < n; ++i)
            workers_.emplace_back([this] { run(); });
    }
    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) t.join();
    }
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    template <class F>
    auto submit(F&& f) -> std::future<std::invoke_result_t<F>> {
        using R = std::invoke_result_t<F>;
        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(f));
        auto fut = task->get_future();
        {
            std::lock_guard<std::mutex> lk(m_);
            q_.emplace([task] { (*task)(); });
        }
        cv_.notify_one();
        return fut;
    }

private:
    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
                if (stop_ && q_.empty()) return;
                job = std::move(q_.front());
                q_.pop();
            }
            job();
        }
    }
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> q_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
};

// ---------------------------------------------------------------- CRC32
static uint32_t crc32(const uint8_t* d, size_t n) {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------- LZSS codec
// Stream = groups of [flag byte][up to 8 items]. Flag bit 0 = literal byte,
// bit 1 = match encoded in 2 bytes: 12-bit (offset-1) | 4-bit (length-3).
namespace lzss {
constexpr int WINDOW = 4096, MIN_MATCH = 3, MAX_MATCH = 18, HASH_BITS = 15, MAX_CHAIN = 32;

void compress(const uint8_t* in, size_t n, Bytes& out) {
    std::vector<int32_t> head(1u << HASH_BITS, -1), prev(n, -1);
    auto hash = [&](size_t i) {
        return ((in[i] << 10) ^ (in[i + 1] << 5) ^ in[i + 2]) & ((1u << HASH_BITS) - 1);
    };
    auto insert = [&](size_t p) {
        if (p + MIN_MATCH <= n) {
            uint32_t h = hash(p);
            prev[p] = head[h];
            head[h] = static_cast<int32_t>(p);
        }
    };
    size_t i = 0, flagPos = 0;
    int bit = 8;
    while (i < n) {
        if (bit == 8) { flagPos = out.size(); out.push_back(0); bit = 0; }
        size_t bestLen = 0, bestOff = 0;
        if (i + MIN_MATCH <= n) {
            size_t maxLen = std::min<size_t>(MAX_MATCH, n - i);
            int32_t cand = head[hash(i)];
            int depth = 0;
            while (cand >= 0 && i - cand <= WINDOW && depth++ < MAX_CHAIN) {
                size_t l = 0;
                while (l < maxLen && in[cand + l] == in[i + l]) ++l;
                if (l > bestLen) {
                    bestLen = l;
                    bestOff = i - cand;
                    if (l == maxLen) break;
                }
                cand = prev[cand];
            }
        }
        if (bestLen >= MIN_MATCH) {
            out[flagPos] |= static_cast<uint8_t>(1u << bit);
            uint16_t v = static_cast<uint16_t>(((bestOff - 1) << 4) | (bestLen - MIN_MATCH));
            out.push_back(v & 0xFF);
            out.push_back(v >> 8);
            for (size_t k = 0; k < bestLen; ++k) insert(i + k);
            i += bestLen;
        } else {
            out.push_back(in[i]);
            insert(i);
            ++i;
        }
        ++bit;
    }
}

bool decompress(const uint8_t* in, size_t n, uint8_t* out, size_t outLen) {
    size_t ip = 0, op = 0;
    while (op < outLen) {
        if (ip >= n) return false;
        uint8_t flags = in[ip++];
        for (int b = 0; b < 8 && op < outLen; ++b) {
            if (flags & (1u << b)) {
                if (ip + 2 > n) return false;
                uint16_t v = static_cast<uint16_t>(in[ip] | (in[ip + 1] << 8));
                ip += 2;
                size_t off = (v >> 4) + 1, len = (v & 0xF) + MIN_MATCH;
                if (off > op || op + len > outLen) return false;
                for (size_t k = 0; k < len; ++k, ++op) out[op] = out[op - off];  // overlap-safe
            } else {
                if (ip >= n) return false;
                out[op++] = in[ip++];
            }
        }
    }
    return true;
}
}  // namespace lzss

// ---------------------------------------------------------------- I/O helpers
static void put32(std::ostream& o, uint32_t v) { o.write(reinterpret_cast<char*>(&v), 4); }
static void put64(std::ostream& o, uint64_t v) { o.write(reinterpret_cast<char*>(&v), 8); }
static uint32_t get32(std::istream& i) {
    uint32_t v = 0;
    if (!i.read(reinterpret_cast<char*>(&v), 4)) throw std::runtime_error("unexpected end of file");
    return v;
}
static uint64_t get64(std::istream& i) {
    uint64_t v = 0;
    if (!i.read(reinterpret_cast<char*>(&v), 8)) throw std::runtime_error("unexpected end of file");
    return v;
}

// File layout (little-endian): "MTZ1" | blockSize u32 | origSize u64 | blocks...
// Block: method u8 (0=stored,1=lzss) | rawLen u32 | compLen u32 | crc32(raw) u32 | payload
constexpr char MAGIC[4] = {'M', 'T', 'Z', '1'};

struct Packed { uint8_t method; uint32_t rawLen, crc; Bytes data; };

static Packed packBlock(Bytes raw) {
    Packed p{1, static_cast<uint32_t>(raw.size()), crc32(raw.data(), raw.size()), {}};
    lzss::compress(raw.data(), raw.size(), p.data);
    if (p.data.size() >= raw.size()) { p.method = 0; p.data = std::move(raw); }  // incompressible
    return p;
}

static void compressFile(const std::string& inPath, const std::string& outPath,
                         size_t threads, size_t blockSize) {
    std::ifstream in(inPath, std::ios::binary | std::ios::ate);
    if (!in) throw std::runtime_error("cannot open input: " + inPath);
    uint64_t total = static_cast<uint64_t>(in.tellg());
    in.seekg(0);
    std::ofstream out(outPath, std::ios::binary);
    if (!out) throw std::runtime_error("cannot open output: " + outPath);

    out.write(MAGIC, 4);
    put32(out, static_cast<uint32_t>(blockSize));
    put64(out, total);

    ThreadPool pool(threads);
    const size_t batch = threads * 2;  // bounds memory: only `batch` blocks in flight
    uint64_t remaining = total;
    while (remaining > 0) {
        std::vector<std::future<Packed>> futs;
        for (size_t b = 0; b < batch && remaining > 0; ++b) {
            size_t len = static_cast<size_t>(std::min<uint64_t>(blockSize, remaining));
            Bytes raw(len);
            in.read(reinterpret_cast<char*>(raw.data()), len);
            remaining -= len;
            auto shared = std::make_shared<Bytes>(std::move(raw));
            futs.push_back(pool.submit([shared] { return packBlock(std::move(*shared)); }));
        }
        for (auto& f : futs) {  // write in order -> deterministic output
            Packed p = f.get();
            out.put(static_cast<char>(p.method));
            put32(out, p.rawLen);
            put32(out, static_cast<uint32_t>(p.data.size()));
            put32(out, p.crc);
            out.write(reinterpret_cast<char*>(p.data.data()), p.data.size());
        }
    }
}

struct Record { uint8_t method; uint32_t rawLen, crc; Bytes data; };

static void decompressFile(const std::string& inPath, const std::string& outPath, size_t threads) {
    std::ifstream in(inPath, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open input: " + inPath);
    char magic[4];
    if (!in.read(magic, 4) || std::memcmp(magic, MAGIC, 4) != 0)
        throw std::runtime_error("not an MTZ file");
    get32(in);  // block size (informational)
    uint64_t remaining = get64(in);
    std::ofstream out(outPath, std::ios::binary);
    if (!out) throw std::runtime_error("cannot open output: " + outPath);

    ThreadPool pool(threads);
    const size_t batch = threads * 2;
    while (remaining > 0) {
        std::vector<std::future<Bytes>> futs;
        for (size_t b = 0; b < batch && remaining > 0; ++b) {
            Record r;
            int m = in.get();
            if (m == EOF) throw std::runtime_error("truncated file");
            r.method = static_cast<uint8_t>(m);
            r.rawLen = get32(in);
            uint32_t compLen = get32(in);
            r.crc = get32(in);
            if (r.rawLen > remaining) throw std::runtime_error("corrupt block header");
            r.data.resize(compLen);
            if (!in.read(reinterpret_cast<char*>(r.data.data()), compLen))
                throw std::runtime_error("truncated block");
            remaining -= r.rawLen;
            auto shared = std::make_shared<Record>(std::move(r));
            futs.push_back(pool.submit([shared]() -> Bytes {
                Bytes raw(shared->rawLen);
                if (shared->method == 0) {
                    if (shared->data.size() != shared->rawLen) throw std::runtime_error("corrupt stored block");
                    raw = std::move(shared->data);
                } else if (!lzss::decompress(shared->data.data(), shared->data.size(), raw.data(), raw.size())) {
                    throw std::runtime_error("corrupt compressed block");
                }
                if (crc32(raw.data(), raw.size()) != shared->crc)
                    throw std::runtime_error("CRC mismatch - data corrupted");
                return raw;
            }));
        }
        for (auto& f : futs) {
            Bytes raw = f.get();  // rethrows worker exceptions here
            out.write(reinterpret_cast<char*>(raw.data()), raw.size());
        }
    }
}

// ---------------------------------------------------------------- CLI
static void usage() {
    std::cerr << "Usage:\n"
                 "  mtz compress   <in> <out> [-t threads] [-b blockKB]\n"
                 "  mtz decompress <in> <out> [-t threads]\n";
}

static uint64_t fileSize(const std::string& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    return f ? static_cast<uint64_t>(f.tellg()) : 0;
}

int main(int argc, char** argv) {
    if (argc < 4) { usage(); return 1; }
    std::string mode = argv[1], inPath = argv[2], outPath = argv[3];
    size_t threads = std::max(1u, std::thread::hardware_concurrency());
    size_t blockKB = 256;
    for (int i = 4; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-t" && i + 1 < argc) threads = std::max(1, std::stoi(argv[++i]));
        else if (a == "-b" && i + 1 < argc) blockKB = std::max(1, std::stoi(argv[++i]));
        else { usage(); return 1; }
    }
    try {
        auto t0 = std::chrono::steady_clock::now();
        if (mode == "compress") compressFile(inPath, outPath, threads, blockKB * 1024);
        else if (mode == "decompress") decompressFile(inPath, outPath, threads);
        else { usage(); return 1; }
        double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        uint64_t a = fileSize(inPath), b = fileSize(outPath);
        std::cout << mode << " done in " << sec << "s with " << threads << " thread(s): "
                  << a << " -> " << b << " bytes";
        if (mode == "compress" && a) std::cout << " (" << 100.0 * b / a << "% of original)";
        std::cout << "\n";
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 2;
    }
}
