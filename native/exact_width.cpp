// Exact half-strip width decider (the research repo's cpp/hsw.cpp, DFA mode with streamed minimization),
// optionally with a checkpoint after every row so a crash or a stop loses at most one row (without
// --checkpoint nothing is saved and every run starts from the beginning).
//
// Row r's language is the set of frontiers (6 rows of occupancy per column) left by fillings of the first
// r rows of the width-W half-strip, as a minimal acyclic DFA. The run ends when the language is empty (no
// rectangle has a side W), accepts the flat frontier (a W x r rectangle tiles), or repeats an earlier row
// exactly (the half-strip fills forever, so this run can never end in a death).
//
// Output on stdout, one line each, flushed:
//   lookahead <k>                                   rows ahead a kept frontier must be fillable (0: all kept)
//   start <row>                                     first row of this run (resumed or fresh)
//   row <r> states <n> words <x> seconds <s>        row r's language; seconds count every run so far
//   counts <n_start> <n_start+1> ...                state counts of every row, just before the verdict
//   dead <r> | rectangle <r> | forever <earlier> <r>
// Errors go to stderr with exit code 2.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

#ifdef _WIN32
#define FSEEK _fseeki64
#define FTELL _ftelli64
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define FSEEK fseeko
#define FTELL ftello
#include <sys/mman.h>
#endif

#ifdef __APPLE__
#include <libproc.h>
#include <os/lock.h>
#include <sys/resource.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <psapi.h>
#else
#include <unistd.h>
#endif

namespace {

// Bytes this process holds, as the app's memory guard counts them; 0 when the OS does not say.
uint64_t memoryInUse() {
#ifdef __APPLE__
    rusage_info_v0 info{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V0, reinterpret_cast<rusage_info_t*>(&info)) != 0) return 0;
    return info.ri_phys_footprint;
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX info{};
    info.cb = sizeof info;
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info), sizeof info)) return 0;
    return info.PrivateUsage;
#else
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long long total = 0, resident = 0;
    const int got = fscanf(f, "%llu %llu", &total, &resident);
    fclose(f);
    return got == 2 ? resident * (uint64_t)sysconf(_SC_PAGESIZE) : 0;
#endif
}

// --memory-mb: what the run may hold. Where a layer fits, its states and sets stay in memory between phases and
// files are written and read while the next step computes; where it would not, they wait on disk and I/O is done
// before the next step starts. Without a budget nothing counts as fitting. The results are the same either way.
uint64_t memoryBudget = 0;
bool fits(uint64_t more) {
    if (memoryBudget == 0) return false;
    const uint64_t used = memoryInUse();
    return used != 0 && used + more <= memoryBudget;
}

// bytes per item that the next phase is expected to need, from the sizes of its records and hash slots (a table is
// at most 70% full), with half as much again for a layer that grows
constexpr uint64_t EXPAND_BYTES_PER_STATE = 48;
constexpr uint64_t SUBSET_BYTES_PER_SET = 28;
constexpr uint64_t SUBSET_BYTES_PER_MEMBER = 6;

// One task at a time on its own thread (reading or writing a file while the others compute).
class Background {
public:
    Background() = default;
    Background(const Background&) = delete;
    Background& operator=(const Background&) = delete;
    ~Background() { wait(); }
    template <class Task>
    void start(Task task) {
        wait();
        thread = std::thread(std::move(task));
    }
    void wait() {
        if (thread.joinable()) thread.join();
    }

private:
    std::thread thread;
};

// A shard's lock. It is held for tens of nanoseconds by many threads: macOS's std::mutex parks its waiters in the
// kernel far too early for that (half of a run's CPU time), os_unfair_lock does not.
#ifdef __APPLE__
class ShardLock {
public:
    void lock() { os_unfair_lock_lock(&l); }
    bool try_lock() { return os_unfair_lock_trylock(&l); }
    void unlock() { os_unfair_lock_unlock(&l); }

private:
    os_unfair_lock l = OS_UNFAIR_LOCK_INIT;
};
#else
using ShardLock = std::mutex;
#endif

// A layer's big arrays get whole pages from the OS and give them back when freed. From the heap, the shards'
// vectors (around a megabyte each, regrown and freed every layer) left about a third of the peak as free
// fragments that the heap kept. Small arrays still come from the heap.
constexpr size_t PAGE_ALLOC_MIN = 1 << 16;

void* allocatePages(size_t bytes) {
#ifdef _WIN32
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

void freePages(void* p, size_t bytes) {
#ifdef _WIN32
    (void)bytes;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, bytes);
#endif
}

template <class T>
struct PageAllocator {
    using value_type = T;
    PageAllocator() = default;
    template <class U>
    PageAllocator(const PageAllocator<U>&) {}
    T* allocate(size_t n) {
        const size_t bytes = n * sizeof(T);
        void* p = bytes < PAGE_ALLOC_MIN ? std::malloc(bytes) : allocatePages(bytes);
        if (!p) throw std::bad_alloc();
        return static_cast<T*>(p);
    }
    void deallocate(T* p, size_t n) {
        const size_t bytes = n * sizeof(T);
        if (bytes < PAGE_ALLOC_MIN) std::free(p);
        else freePages(p, bytes);
    }
    friend bool operator==(const PageAllocator&, const PageAllocator&) { return true; }
};
template <class T>
using BigVector = std::vector<T, PageAllocator<T>>;
// The same, with elements that resize() adds left as they are: zero in a fresh vector that never grew or shrank,
// otherwise anything. For arrays that are filled right after they are sized, and for fresh hash tables. It also
// keeps reserved memory untouched, so reserving more than is used costs nothing where the OS overcommits.
template <class T>
struct RawAllocator : PageAllocator<T> {
    using value_type = T;
    RawAllocator() = default;
    template <class U>
    RawAllocator(const RawAllocator<U>&) {}
    template <class U>
    struct rebind { using other = RawAllocator<U>; };
    T* allocate(size_t n) {
        const size_t bytes = n * sizeof(T);
        void* p = bytes < PAGE_ALLOC_MIN ? std::calloc(1, bytes) : allocatePages(bytes);
        if (!p) throw std::bad_alloc();
        return static_cast<T*>(p);
    }
    template <class U>
    void construct(U*) {}
    template <class U, class... Args>
    void construct(U* p, Args&&... args) { ::new ((void*)p) U(std::forward<Args>(args)...); }
    friend bool operator==(const RawAllocator&, const RawAllocator&) { return true; }
};
template <class T>
using RawVector = std::vector<T, RawAllocator<T>>;

// n elements with whatever contents: unlike resize(), growing neither copies the old ones nor doubles the capacity
template <class T>
void refit(RawVector<T>& v, size_t n) {
    if (n > v.capacity()) {
        RawVector<T>().swap(v);
        v.reserve(n + n / 8);
    }
    v.resize(n);
}

// Room reserved for a shard beyond the previous layer's count. Windows charges reserved memory as if it were used.
#ifdef _WIN32
constexpr bool RESERVE_SHARDS = false;
#else
constexpr bool RESERVE_SHARDS = true;
#endif

using Cell = std::pair<int, int>;  // (row, col)
constexpr int SYMBOLS = 64;        // 6 rows of occupancy per column
constexpr int LEFT_REACH = 3;      // a piece anchored at column c touches columns >= c-3
constexpr int RIGHT_REACH = 6;     // ... and <= c+6
constexpr int COL_BITS = 7;        // rows r..r+6 inside the transducer
constexpr int MAX_ROWS = COL_BITS;
constexpr int32_t FLUSH_BASE = -2;  // NFA state q = -2 - k: the end flush with k columns emitted
constexpr char CHECKPOINT_MAGIC[8] = {'F', 'E', '7', '0', 'X', 'W', '0', '2'};
constexpr char CHECKPOINT_MAGIC_GLOBAL_IDS[8] = {'F', 'E', '7', '0', 'X', 'W', '0', '1'};  // up to 0.14.7
constexpr char CHECKPOINT_END[4] = {'E', 'N', 'D', '!'};
constexpr size_t IO_CHUNK = 1 << 26;
constexpr int DEFAULT_START_ROW = 8;
constexpr int MAX_THREADS = 256;
// rows this small keep their canonical form, so a repeat of one is confirmed at once (--small-rows)
constexpr size_t SMALL_ROW_STATES = 1 << 15;
// kept rows this small stay in memory for the last `lookahead` rows, to find the exact death row
constexpr size_t RECENT_ROW_STATES = 1 << 22;
// layers smaller than this are summarized on one thread
constexpr size_t SUMMARY_THREAD_STATES = 1 << 14;

[[noreturn]] void fail(const std::string& message) {
    std::cerr << "error: " << message << "\n" << std::flush;
    std::exit(2);
}

using Window = unsigned __int128;  // the transducer's columns c-3..c+6, 7 bits each, column c-3 lowest

struct Orientation {
    std::vector<Cell> cells;  // (dr >= 0, dc), relative to the first row-major cell
    int minDc = 0;
    Window mask = 0;  // its cells in a Window anchored at column c
};

std::vector<Cell> normalize(std::vector<Cell> c) {
    int mr = 1 << 30, mc = 1 << 30;
    for (auto& p : c) { mr = std::min(mr, p.first); mc = std::min(mc, p.second); }
    for (auto& p : c) { p.first -= mr; p.second -= mc; }
    std::sort(c.begin(), c.end());
    return c;
}

std::vector<Orientation> orientationsOf(const std::vector<Cell>& base) {
    std::set<std::vector<Cell>> found;
    auto cur = normalize(base);
    for (int f = 0; f < 2; f++) {
        for (int r = 0; r < 4; r++) {
            found.insert(cur);
            std::vector<Cell> turned;
            for (auto& p : cur) turned.push_back({p.second, -p.first});
            cur = normalize(turned);
        }
        std::vector<Cell> flipped;
        for (auto& p : cur) flipped.push_back({p.first, -p.second});
        cur = normalize(flipped);
    }
    std::vector<Orientation> out;
    for (auto& o : found) {
        Orientation ori;
        for (auto& c : o) {
            int dr = c.first - o[0].first, dc = c.second - o[0].second;
            if (dr >= MAX_ROWS || dc < -LEFT_REACH || dc > RIGHT_REACH)
                fail("the piece must fit in 7 rows and 3 columns left / 6 right of its first cell");
            ori.cells.push_back({dr, dc});
            ori.minDc = std::min(ori.minDc, dc);
            ori.mask |= (Window)1 << (COL_BITS * (LEFT_REACH + dc) + dr);
        }
        out.push_back(ori);
    }
    return out;
}

// Dense DFA over frontier columns, for the width-independent first rows.
struct Dfa {
    std::vector<std::array<int32_t, SYMBOLS>> next;  // -1 = dead
    std::vector<char> accept;
    int32_t start = 0;
    size_t size() const { return next.size(); }
};

// Transducer state (one input column consumed per step).
// win: columns c-3..c-1 (finalized except output), 7 bits each; pend: columns c..c+6 from placed pieces.
// cap and win share one 32-bit word: a layer holds tens of millions of these, and 16 bytes beat 24.
struct NState {
    int32_t q;
    uint32_t cap : 2;  // min(columns processed, 3)
    uint32_t win : 3 * COL_BITS;
    uint64_t pend;
    bool operator==(const NState& o) const { return q == o.q && cap == o.cap && win == o.win && pend == o.pend; }
};
static_assert(sizeof(NState) == 16, "a transducer state should pack into 16 bytes");
struct NStateHash {
    size_t operator()(const NState& s) const {
        uint64_t h = (uint64_t)(uint32_t)s.q * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)s.win << 3 | s.cap);
        h ^= s.pend + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 31;
        return h;
    }
};

inline uint32_t colOf(uint64_t packed, int i) { return (packed >> (i * COL_BITS)) & 0x7F; }

// Every way to consume input column x in state s: (output symbol or -1, next state). `nq` is the input
// automaton's state after x.
void stepColumn(const std::vector<Orientation>& oris, const NState& s, int x, int32_t nq,
                std::vector<std::pair<int, NState>>& out) {
    uint32_t p0 = colOf(s.pend, 0);
    if (x & p0) return;
    constexpr int CUR = LEFT_REACH * COL_BITS;  // column c's first bit
    const Window cols = (Window)s.win | (Window)(x | p0) << CUR | (Window)(s.pend >> COL_BITS) << (CUR + COL_BITS);
    auto emit = [&](Window c) {
        NState n;
        n.q = nq;
        n.cap = (uint8_t)std::min(s.cap + 1, LEFT_REACH);
        n.win = (uint32_t)(c >> COL_BITS) & ((1u << (3 * COL_BITS)) - 1);
        n.pend = (uint64_t)(c >> (CUR + COL_BITS)) & ((1ULL << (6 * COL_BITS)) - 1);
        out.push_back({s.cap == LEFT_REACH ? (int)(((uint32_t)c & 0x7F) >> 1) : -1, n});
    };
    if ((cols >> CUR) & 1) { emit(cols); return; }
    for (auto& o : oris) {
        if (o.minDc < -(int)s.cap) continue;  // would cross the left wall
        if (cols & o.mask) continue;
        emit(cols | o.mask);
    }
}

// The end flush: after the last column, emit the three window columns, then accept.
void flushStep(const NState& s, bool inputAccepts, std::vector<std::pair<int, NState>>& out) {
    if (s.q >= 0) {
        if (inputAccepts && s.pend == 0 && s.cap == LEFT_REACH) {
            NState f = s;
            f.q = FLUSH_BASE - 1;
            out.push_back({(int)((s.win & 0x7F) >> 1), f});
        }
        return;
    }
    int k = FLUSH_BASE - s.q;
    if (k < 3) {
        NState f = s;
        f.q = FLUSH_BASE - (k + 1);
        out.push_back({(int)(((s.win >> (k * COL_BITS)) & 0x7F) >> 1), f});
    }
}

// The next row's language by subset construction over the transducer (outputs as the alphabet).
Dfa nextLanguageDense(const std::vector<Orientation>& oris, const Dfa& in) {
    std::unordered_map<NState, int32_t, NStateHash> nid;
    std::vector<NState> nstates;
    auto internN = [&](const NState& s) -> int32_t {
        auto it = nid.find(s);
        if (it != nid.end()) return it->second;
        int32_t id = (int32_t)nstates.size();
        nid.emplace(s, id);
        nstates.push_back(s);
        return id;
    };
    std::vector<std::vector<std::pair<int8_t, int32_t>>> ntrans;
    std::vector<char> ntransDone;
    std::vector<std::pair<int, NState>> buf;
    auto transitionsOf = [&](int32_t id) -> const std::vector<std::pair<int8_t, int32_t>>& {
        if ((int32_t)ntrans.size() <= id) { ntrans.resize(nstates.size() * 2 + 16); ntransDone.resize(nstates.size() * 2 + 16, 0); }
        if (ntransDone[id]) return ntrans[id];
        NState s = nstates[id];
        buf.clear();
        if (s.q >= 0)
            for (int x = 0; x < SYMBOLS; x++) { int32_t nq = in.next[s.q][x]; if (nq >= 0) stepColumn(oris, s, x, nq, buf); }
        flushStep(s, s.q >= 0 && in.accept[s.q], buf);
        std::vector<std::pair<int8_t, int32_t>> res;
        for (auto& [sym, n] : buf) res.push_back({(int8_t)sym, internN(n)});
        if ((int32_t)ntrans.size() <= id) { ntrans.resize(nstates.size() * 2 + 16); ntransDone.resize(nstates.size() * 2 + 16, 0); }
        ntrans[id] = std::move(res);
        ntransDone[id] = 1;
        return ntrans[id];
    };
    auto isAccept = [&](int32_t id) { return nstates[id].q == FLUSH_BASE - 3; };

    std::vector<int32_t> cur{internN(NState{in.start, 0, 0, 0})};
    for (int k = 0; k < LEFT_REACH; k++) {
        std::set<int32_t> nxt;
        for (int32_t id : cur) for (auto& [sym, t] : transitionsOf(id)) if (sym == -1) nxt.insert(t);
        cur.assign(nxt.begin(), nxt.end());
    }

    struct SetHash {
        size_t operator()(const std::vector<int32_t>& set) const {
            uint64_t h = 0x9E3779B97F4A7C15ULL ^ set.size();
            for (int32_t x : set) { h ^= (uint64_t)(uint32_t)x + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2); h *= 0xBF58476D1CE4E5B9ULL; }
            return h ^ (h >> 29);
        }
    };
    std::unordered_map<std::vector<int32_t>, int32_t, SetHash> did;
    std::vector<std::vector<int32_t>> sets;
    Dfa out;
    auto internD = [&](const std::vector<int32_t>& set) -> int32_t {
        auto it = did.find(set);
        if (it != did.end()) return it->second;
        int32_t id = (int32_t)sets.size();
        did.emplace(set, id);
        sets.push_back(set);
        std::array<int32_t, SYMBOLS> row;
        row.fill(-1);
        out.next.push_back(row);
        out.accept.push_back(0);
        return id;
    };
    if (cur.empty()) { internD({}); return out; }
    internD(cur);
    std::array<std::vector<int32_t>, SYMBOLS> succ;
    for (size_t d = 0; d < sets.size(); d++) {
        const std::vector<int32_t> set = sets[d];  // a copy: interning below may grow `sets`
        bool acc = false;
        for (auto& v : succ) v.clear();
        for (int32_t id : set) {
            if (isAccept(id)) acc = true;
            for (auto& [sym, t] : transitionsOf(id)) if (sym >= 0) succ[sym].push_back(t);
        }
        out.accept[d] = acc;
        for (int a = 0; a < SYMBOLS; a++) {
            if (succ[a].empty()) continue;
            std::sort(succ[a].begin(), succ[a].end());
            succ[a].erase(std::unique(succ[a].begin(), succ[a].end()), succ[a].end());
            out.next[d][a] = internD(succ[a]);
        }
    }
    return out;
}

class IdTable;

// Moore refinement of `cls` (-1 marks a state outside the automaton) under target(v, a), a < m (-1: none),
// until the number of classes stops changing. Signatures are hashed; classes are numbered in order of first
// appearance over increasing v, as a std::map of signatures numbered that way would.
template <class Target>
size_t refineClasses(std::vector<int32_t>& cls, int m, Target target);

// Trim to reachable and co-reachable states, then Moore refinement.
Dfa minimizeDense(const Dfa& d) {
    size_t n = d.size();
    std::vector<std::vector<int32_t>> pred(n);
    for (size_t i = 0; i < n; i++) for (int a = 0; a < SYMBOLS; a++) if (d.next[i][a] >= 0) pred[d.next[i][a]].push_back((int32_t)i);
    std::vector<char> co(n, 0), reach(n, 0);
    std::vector<int32_t> st;
    for (size_t i = 0; i < n; i++) if (d.accept[i]) { co[i] = 1; st.push_back((int32_t)i); }
    while (!st.empty()) { int32_t v = st.back(); st.pop_back(); for (int32_t p : pred[v]) if (!co[p]) { co[p] = 1; st.push_back(p); } }
    if (co[d.start]) { reach[d.start] = 1; st.push_back(d.start); }
    while (!st.empty()) {
        int32_t v = st.back();
        st.pop_back();
        for (int a = 0; a < SYMBOLS; a++) { int32_t t = d.next[v][a]; if (t >= 0 && co[t] && !reach[t]) { reach[t] = 1; st.push_back(t); } }
    }
    std::vector<int32_t> alive;
    for (size_t i = 0; i < n; i++) if (reach[i]) alive.push_back((int32_t)i);
    Dfa out;
    std::array<int32_t, SYMBOLS> empty;
    empty.fill(-1);
    if (alive.empty()) { out.next.push_back(empty); out.accept.push_back(0); return out; }
    std::vector<int32_t> cls(n, -1);
    for (int32_t v : alive) cls[v] = d.accept[v] ? 1 : 0;
    const size_t numCls = refineClasses(cls, SYMBOLS, [&](size_t v, int a) {
        int32_t t = d.next[v][a];
        return t >= 0 && reach[t] ? t : -1;
    });
    out.next.assign(numCls, empty);
    out.accept.assign(numCls, 0);
    for (int32_t v : alive) {
        int32_t c = cls[v];
        out.accept[c] = d.accept[v];
        for (int a = 0; a < SYMBOLS; a++) { int32_t t = d.next[v][a]; if (t >= 0 && reach[t]) out.next[c][a] = cls[t]; }
    }
    out.start = cls[d.start];
    return out;
}

// Edge offsets in 5 bytes each instead of 8 (a 32-bit low part and an 8-bit high part, so up to 2^40
// edges): with about 2 edges per state this is a fifth of a row automaton's memory.
class Offsets {
public:
    Offsets() { push_back(0); }
    void push_back(uint64_t x) {
        if (x >> 40) fail("an automaton has too many edges for 40-bit offsets");
        lo.push_back((uint32_t)x);
        hi.push_back((uint8_t)(x >> 32));
    }
    uint64_t operator[](size_t i) const { return (uint64_t)hi[i] << 32 | lo[i]; }
    void clear() {
        std::vector<uint32_t>().swap(lo);
        std::vector<uint8_t>().swap(hi);
    }
    void reserve(size_t n) {
        lo.reserve(n);
        hi.reserve(n);
    }

private:
    std::vector<uint32_t> lo;
    std::vector<uint8_t> hi;
};

// Sparse layered DFA: edges of state v are off[v]..off[v+1], in increasing symbol order.
struct SDfa {
    Offsets off;
    std::vector<uint8_t> sym;
    std::vector<int32_t> tgt;
    std::vector<uint8_t> acc;
    int32_t start = 0;
    size_t size() const { return acc.size(); }
    int32_t next(int32_t v, int a) const {
        for (uint64_t e = off[v]; e < off[v + 1]; e++) if (sym[e] == a) return tgt[e];
        return -1;
    }
    void release() { *this = SDfa(); off.clear(); }
    static SDfa emptyLanguage() { SDfa d; d.acc.push_back(0); d.off.push_back(0); return d; }
};

// Open-addressing table of int32 ids; key equality supplied by the caller. Each slot keeps the low 32 bits of
// its key's hash: a probe compares keys only when they match (most probes then never touch the keys' memory),
// and growing needs no key at all (slot indices are low hash bits, and tables stay below 2^32 slots).
class IdTable {
public:
    explicit IdTable(size_t initialSlots = 1 << 16) { slots.assign(initialSlots, Slot{-1, 0}); }
    template <class Eq, class Make>
    int32_t findOrInsert(uint64_t h, Eq eq, Make make) {
        if ((count + 1) * 10 > slots.size() * 7) grow();  // at most 70% full: tags keep long probes cheap
        const uint32_t tag = (uint32_t)h;
        size_t mask = slots.size() - 1, i = h & mask;
        while (slots[i].id >= 0) {
            if (slots[i].tag == tag && eq(slots[i].id)) return slots[i].id;
            i = (i + 1) & mask;
        }
        int32_t id = make();
        slots[i] = Slot{id, tag};
        count++;
        return id;
    }

private:
    struct Slot {
        int32_t id;
        uint32_t tag;
    };
    BigVector<Slot> slots;
    size_t count = 0;
    void grow() {
        if (slots.size() >= (1ULL << 31)) fail("a hash table outgrew 32-bit slot tags");
        BigVector<Slot> old;
        old.swap(slots);
        slots.assign(old.size() * 2, Slot{-1, 0});
        size_t mask = slots.size() - 1;
        for (const Slot& s : old) {
            if (s.id < 0) continue;
            size_t i = s.tag & mask;
            while (slots[i].id >= 0) i = (i + 1) & mask;
            slots[i] = s;
        }
    }
};

template <class Target>
size_t refineClasses(std::vector<int32_t>& cls, int m, Target target) {
    const size_t n = cls.size();
    // the edges once, sparsely: most of a dense automaton's entries are -1
    std::vector<uint64_t> off(n + 1, 0);
    std::vector<uint8_t> sym;
    std::vector<int32_t> tgt;
    for (size_t v = 0; v < n; v++) {
        if (cls[v] >= 0)
            for (int a = 0; a < m; a++)
                if (int32_t t = target(v, a); t >= 0) { sym.push_back((uint8_t)a); tgt.push_back(t); }
        off[v + 1] = sym.size();
    }
    std::vector<int32_t> next(n, -1), rep;
    size_t classes = SIZE_MAX;
    while (true) {
        rep.clear();
        IdTable table(1 << 10);
        for (size_t v = 0; v < n; v++) {
            if (cls[v] < 0) continue;
            uint64_t h = 0x9E3779B97F4A7C15ULL ^ (uint32_t)cls[v];
            for (uint64_t x = off[v]; x < off[v + 1]; x++) {
                h ^= ((uint64_t)sym[x] << 32 | (uint32_t)cls[tgt[x]]) + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                h *= 0xBF58476D1CE4E5B9ULL;
            }
            h ^= h >> 29;
            auto same = [&](int32_t c) {
                size_t r = (size_t)rep[c];
                if (cls[r] != cls[v] || off[r + 1] - off[r] != off[v + 1] - off[v]) return false;
                for (uint64_t x = off[r], y = off[v]; x < off[r + 1]; x++, y++)
                    if (sym[x] != sym[y] || cls[tgt[x]] != cls[tgt[y]]) return false;
                return true;
            };
            next[v] = table.findOrInsert(h, same, [&]() {
                rep.push_back((int32_t)v);
                return (int32_t)rep.size() - 1;
            });
        }
        cls.swap(next);
        if (rep.size() == classes) return classes;
        classes = rep.size();
    }
}

// A fixed set of worker threads that run one parallel loop at a time; the calling thread works too.
class Workers {
public:
    explicit Workers(int threads) : count(std::max(1, threads)) {
        for (int i = 1; i < count; i++) pool.emplace_back([this, i] { loop(i); });
    }
    ~Workers() {
        {
            std::lock_guard<std::mutex> lock(m);
            stop = true;
        }
        wake.notify_all();
        for (auto& t : pool) t.join();
    }
    Workers(const Workers&) = delete;
    Workers& operator=(const Workers&) = delete;

    int size() const { return count; }

    // With --progress, "progress PHASE DONE TOTAL" on stdout (columns of the row being built), at most once a
    // second. The workers carry it because every long phase is handed them; it is called between parallel steps.
    void enableProgress() { progressOn = true; }
    void progress(const char* phase, size_t done, size_t total) {
        if (!progressOn) return;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastProgress < PROGRESS_INTERVAL) return;
        lastProgress = now;
        std::cout << "progress " << phase << " " << std::min(done, total) << " " << total << "\n" << std::flush;
    }

    // body(begin, end) on chunks of [0, n), `grain` items each, spread over the threads
    void forRange(size_t n, size_t grain, const std::function<void(size_t, size_t)>& body) {
        forRange(n, grain, [&](size_t b, size_t e, int) { body(b, e); });
    }

    // the same, with the index (0..size()-1) of the thread running each chunk
    void forRange(size_t n, size_t grain, const std::function<void(size_t, size_t, int)>& body) {
        if (n == 0) return;
        grain = std::max<size_t>(1, grain);
        if (count == 1 || n <= grain) { body(0, n, 0); return; }
        {
            std::lock_guard<std::mutex> lock(m);
            job = &body;
            total = n;
            chunk = grain;
            nextItem = 0;
            busy = count - 1;
            generation++;
        }
        wake.notify_all();
        work(0);
        std::unique_lock<std::mutex> lock(m);
        finished.wait(lock, [&] { return busy == 0; });
        job = nullptr;
    }

private:
    int count;
    std::vector<std::thread> pool;
    static constexpr std::chrono::seconds PROGRESS_INTERVAL{1};
    bool progressOn = false;
    std::chrono::steady_clock::time_point lastProgress{};
    std::mutex m;
    std::condition_variable wake, finished;
    const std::function<void(size_t, size_t, int)>* job = nullptr;
    size_t total = 0, chunk = 1;
    std::atomic<size_t> nextItem{0};
    int busy = 0;
    uint64_t generation = 0;
    bool stop = false;

    void work(int worker) {
        while (true) {
            size_t begin = nextItem.fetch_add(chunk);
            if (begin >= total) return;
            (*job)(begin, std::min(total, begin + chunk), worker);
        }
    }

    void loop(int worker) {
        uint64_t seen = 0;
        while (true) {
            std::unique_lock<std::mutex> lock(m);
            wake.wait(lock, [&] { return stop || generation != seen; });
            if (stop) return;
            seen = generation;
            lock.unlock();
            work(worker);
            lock.lock();
            if (--busy == 0) finished.notify_one();
        }
    }
};

// Distinct items interned from many threads at once, in SHARDS separately locked tables. An id is
// (index in its shard << SHARD_BITS | shard) until finish() numbers all items densely, shard by shard.
constexpr int SHARD_BITS = 8;
constexpr uint32_t SHARDS = 1u << SHARD_BITS;
constexpr uint64_t SHARD_LIMIT = (1ULL << (32 - SHARD_BITS)) - 1;  // items per shard (ShardTable keeps id + 1)

inline uint32_t shardOf(uint64_t h) { return (uint32_t)(h >> (64 - SHARD_BITS)); }

// The shards' vectors hold most of a layer: growing them by a quarter instead of doubling leaves at most a
// fifth of them empty instead of half, for a few more copies of cheap items.
template <class V>
void makeRoom(V& v, size_t more) {
    if (v.size() + more <= v.capacity()) return;
    v.reserve(std::max(v.size() + more, v.size() + v.size() / 4 + 16));
}

// One shard of a sharded hash table. A slot is 4 bytes: the id plus one (ids stay below SHARD_LIMIT) and 8 bits
// of the key's hash, so most probes never touch the key. Sized for the items it expects, with room for a tenth
// more, rather than to a power of two; growing re-hashes the keys (hashOf), which that room makes rare. Bits
// 0-31 of the hash place a key, 32-39 are its tag; the top bits choose the shard.
class ShardTable {
public:
    explicit ShardTable(size_t expected = 0) {
        Slots fresh(std::max<size_t>(MIN_SLOTS, expected * 11 / 7 + 1));
        slots.swap(fresh);
    }
    template <class Eq, class Make, class HashOf>
    int32_t findOrInsert(uint64_t h, Eq eq, Make make, HashOf hashOf) {
        if ((count + 1) * 10 > slots.size() * 7) grow(hashOf);  // at most 70% full
        const uint32_t tag = (uint32_t)(h >> 32) & 0xFF;
        size_t i = home(h);
        while (slots[i] != 0) {
            if (slots[i] >> 24 == tag && eq((int32_t)(slots[i] & ID_MASK) - 1)) return (int32_t)(slots[i] & ID_MASK) - 1;
            if (++i == slots.size()) i = 0;
        }
        int32_t id = make();
        slots[i] = tag << 24 | (uint32_t)(id + 1);
        count++;
        return id;
    }

private:
    static constexpr size_t MIN_SLOTS = 64;
    static constexpr uint32_t ID_MASK = (1u << 24) - 1;
    static_assert(SHARD_LIMIT <= ID_MASK, "a shard's ids must fit a slot");
    using Slots = RawVector<uint32_t>;
    Slots slots;
    size_t count = 0;
public:
    void prefetchSlot(uint64_t h) const { __builtin_prefetch(&slots[home(h)]); }
    int32_t peek(uint64_t h) const {
        uint32_t v = slots[home(h)];
        return v != 0 && v >> 24 == ((uint32_t)(h >> 32) & 0xFF) ? (int32_t)(v & ID_MASK) - 1 : -1;
    }
private:
    size_t home(uint64_t h) const { return (size_t)(((h & 0xFFFFFFFFULL) * slots.size()) >> 32); }
    template <class HashOf>
    void grow(HashOf hashOf) {
        Slots old;
        old.swap(slots);
        { Slots fresh(old.size() * 2); slots.swap(fresh); }
        for (uint32_t slot : old) {
            if (slot == 0) continue;
            size_t i = home(hashOf((int32_t)(slot & ID_MASK) - 1));
            while (slots[i] != 0) if (++i == slots.size()) i = 0;
            slots[i] = slot;
        }
    }
};

// a shard's share of a table expected to hold `items` in all
inline size_t perShard(size_t items) { return items / SHARDS; }

class ShardOffsets {
public:
    std::array<uint64_t, SHARDS + 1> start{};
    int32_t dense(uint32_t sparse) const { return (int32_t)(start[sparse & (SHARDS - 1)] + (sparse >> SHARD_BITS)); }
    uint64_t total() const { return start[SHARDS]; }
    // the shard holding dense index i (the last k with start[k] <= i, so never an empty shard)
    uint32_t shardOf(uint64_t i) const {
        return (uint32_t)(std::upper_bound(start.begin(), start.end(), i) - start.begin() - 1);
    }
};

// A layer's items as the shards built them, moved in rather than concatenated: dense index i is item
// i - offsets.start[k] of segment k.
template <class T>
class Segmented {
public:
    std::array<BigVector<T>, SHARDS> segment;
    ShardOffsets offsets;
    Segmented() = default;
    explicit Segmented(const std::vector<T>& items) {
        for (uint32_t k = 1; k <= SHARDS; k++) offsets.start[k] = items.size();
        segment[0].assign(items.begin(), items.end());
    }
    size_t size() const { return offsets.total(); }
    bool empty() const { return size() == 0; }
    const T& operator[](uint64_t i) const {
        uint32_t k = offsets.shardOf(i);
        return segment[k][i - offsets.start[k]];
    }
};

// Sets of int32 the same way: each shard's pool and set offsets moved in; a set lies in one shard.
class SegmentedSets {
public:
    std::array<BigVector<int32_t>, SHARDS> pool;
    std::array<BigVector<uint32_t>, SHARDS> start;  // start[k][j]..start[k][j + 1] in pool[k]
    ShardOffsets offsets;
    explicit SegmentedSets(const std::vector<int32_t>& set) {
        for (uint32_t k = 1; k <= SHARDS; k++) offsets.start[k] = 1;
        start[0] = {0, (uint32_t)set.size()};
        pool[0].assign(set.begin(), set.end());
    }
    SegmentedSets() = default;
    size_t size() const { return offsets.total(); }
    std::span<const int32_t> operator[](uint64_t d) const {
        uint32_t k = offsets.shardOf(d);
        uint64_t j = d - offsets.start[k];
        return {pool[k].data() + start[k][j], start[k][j + 1] - start[k][j]};
    }
};

// A task's items (by their hashes) grouped by shard, so that each shard is locked once per task instead of once per
// item, and its memory can be prefetched meanwhile.
struct Buckets {
    std::vector<uint32_t> order;
    std::array<uint32_t, SHARDS + 1> at{};
    void build(const std::vector<uint64_t>& h) {
        at.fill(0);
        for (uint64_t x : h) at[shardOf(x) + 1]++;
        for (uint32_t k = 0; k < SHARDS; k++) at[k + 1] += at[k];
        order.resize(h.size());
        auto pos = at;
        for (uint32_t i = 0; i < h.size(); i++) order[pos[shardOf(h[i])]++] = i;
    }
    // body(shard, its items, their number) under each shard's lock, starting at shard `first` (so that tasks meet
    // rarely); a shard that is busy is left for a second round
    template <class LockOf, class Body>
    void each(uint32_t first, LockOf lockOf, Body body) const {
        std::array<uint8_t, SHARDS> todo;
        uint32_t left = 0;
        for (uint32_t k = 0; k < SHARDS; k++) { todo[k] = at[k] != at[k + 1]; left += todo[k]; }
        first &= SHARDS - 1;
        for (int round = 0; left > 0; round++)
            for (uint32_t j = 0; j < SHARDS; j++) {
                uint32_t k = (first + j) & (SHARDS - 1);
                if (!todo[k]) continue;
                auto& l = lockOf(k);
                if (round == 0) { if (!l.try_lock()) continue; } else l.lock();
                body(k, order.data() + at[k], at[k + 1] - at[k]);
                l.unlock();
                todo[k] = 0;
                left--;
            }
    }
};

template <class T, class Hash>
class ShardedIds {
public:
    // `expected`: about how many items will come (the previous layer's count), so tables rarely grow
    explicit ShardedIds(size_t expected = 0) {
        for (auto& s : shards) {
            s.table = ShardTable(perShard(expected));
            if (RESERVE_SHARDS) s.items.reserve(perShard(expected) * 3 / 2);
        }
    }
    template <class Set>
    void internBatch(const std::vector<T>& in, const std::vector<uint64_t>& h, Buckets& bk, uint32_t first, Set set) {
        bk.build(h);
        bk.each(first, [&](uint32_t k) -> ShardLock& { return shards[k].m; }, [&](uint32_t k, const uint32_t* idx, uint32_t n) {
            Shard& s = shards[k];
            for (uint32_t i = 0; i < n; i++) s.table.prefetchSlot(h[idx[i]]);
            for (uint32_t i = 0; i < n; i++) if (int32_t id = s.table.peek(h[idx[i]]); id >= 0) __builtin_prefetch(&s.items[id]);
            for (uint32_t i = 0; i < n; i++) {
                const T& item = in[idx[i]];
                int32_t local = s.table.findOrInsert(
                    h[idx[i]], [&](int32_t id) { return s.items[id] == item; },
                    [&]() {
                        if (s.items.size() >= SHARD_LIMIT) fail("too many states in one layer for 32-bit ids");
                        makeRoom(s.items, 1);
                        s.items.push_back(item);
                        return (int32_t)s.items.size() - 1;
                    },
                    [&](int32_t id) { return Hash{}(s.items[id]); });
                set(idx[i], (uint32_t)local << SHARD_BITS | k);
            }
        });
    }
    uint32_t intern(const T& item) {
        uint64_t h = Hash{}(item);
        uint32_t k = shardOf(h);
        Shard& s = shards[k];
        std::lock_guard<ShardLock> lock(s.m);
        int32_t local = s.table.findOrInsert(
            h, [&](int32_t id) { return s.items[id] == item; },
            [&]() {
                if (s.items.size() >= SHARD_LIMIT) fail("too many states in one layer for 32-bit ids");
                makeRoom(s.items, 1);
                s.items.push_back(item);
                return (int32_t)s.items.size() - 1;
            },
            [&](int32_t id) { return Hash{}(s.items[id]); });
        return (uint32_t)local << SHARD_BITS | k;
    }
    // every item in dense order (its offsets also map interned ids to dense ones); empties the shards. `shrink`
    // drops growth slack for items that stay in memory (a copy, so not for items written to disk at once)
    Segmented<T> finish(bool shrink = true) {
        Segmented<T> out;
        for (uint32_t k = 0; k < SHARDS; k++) out.offsets.start[k + 1] = out.offsets.start[k] + shards[k].items.size();
        if (out.offsets.total() >= INT32_MAX) fail("too many states in one layer for 32-bit ids");
        for (uint32_t k = 0; k < SHARDS; k++) {
            if (shrink) shards[k].items.shrink_to_fit();
            out.segment[k] = std::move(shards[k].items);
            shards[k].items.clear();  // moved-from: make it certainly empty
            shards[k].table = ShardTable();
        }
        return out;
    }

private:
    struct alignas(128) Shard {
        ShardLock m;
        ShardTable table;
        BigVector<T> items;
    };
    std::array<Shard, SHARDS> shards;
};

uint64_t hashInts(const int32_t* p, size_t n);

// Sets of int32 (sorted, as the caller hands them in) interned like ShardedIds.
class ShardedSets {
public:
    explicit ShardedSets(size_t expected = 0, size_t expectedPool = 0) {
        for (auto& s : shards) {
            s.table = ShardTable(perShard(expected));
            if (RESERVE_SHARDS) { s.start.reserve(perShard(expected) * 3 / 2 + 1); s.pool.reserve(perShard(expectedPool) * 3 / 2); }
        }
    }
    // set i is pool[at[i]..at[i+1])
    template <class Set>
    void internBatch(const std::vector<int32_t>& in, const std::vector<uint32_t>& at, const std::vector<uint64_t>& h, Buckets& bk, uint32_t first, Set set) {
        bk.build(h);
        bk.each(first, [&](uint32_t k) -> ShardLock& { return shards[k].m; }, [&](uint32_t k, const uint32_t* idx, uint32_t n) {
            Shard& s = shards[k];
            for (uint32_t i = 0; i < n; i++) s.table.prefetchSlot(h[idx[i]]);
            for (uint32_t i = 0; i < n; i++) if (int32_t id = s.table.peek(h[idx[i]]); id >= 0) __builtin_prefetch(&s.start[id]);
            for (uint32_t i = 0; i < n; i++) if (int32_t id = s.table.peek(h[idx[i]]); id >= 0) __builtin_prefetch(s.pool.data() + s.start[id]);
            for (uint32_t i = 0; i < n; i++) {
                const int32_t* p = in.data() + at[idx[i]];
                const size_t len = at[idx[i] + 1] - at[idx[i]];
                auto same = [&](int32_t id) {
                    uint64_t a = s.start[id], b = s.start[id + 1];
                    return b - a == len && std::equal(p, p + len, s.pool.begin() + a);
                };
                int32_t local = s.table.findOrInsert(h[idx[i]], same, [&]() {
                    if (s.start.size() > SHARD_LIMIT) fail("too many states in one layer for 32-bit ids");
                    if (s.pool.size() + len > UINT32_MAX) fail("a layer's sets are too large for 32-bit offsets");
                    makeRoom(s.pool, len);
                    s.pool.insert(s.pool.end(), p, p + len);
                    makeRoom(s.start, 1);
                    s.start.push_back((uint32_t)s.pool.size());
                    return (int32_t)s.start.size() - 2;
                }, [&](int32_t id) { return hashInts(s.pool.data() + s.start[id], s.start[id + 1] - s.start[id]); });
                set(idx[i], (uint32_t)local << SHARD_BITS | k);
            }
        });
    }
    bool empty() const {
        for (auto& s : shards) if (s.start.size() > 1) return false;
        return true;
    }
    // every set in dense order (its offsets also map interned ids to dense ones); empties the shards
    SegmentedSets finish() {
        SegmentedSets out;
        for (uint32_t k = 0; k < SHARDS; k++) out.offsets.start[k + 1] = out.offsets.start[k] + shards[k].start.size() - 1;
        if (out.offsets.total() >= INT32_MAX) fail("too many states in one layer for 32-bit ids");
        for (uint32_t k = 0; k < SHARDS; k++) {
            Shard& s = shards[k];  // no shrink_to_fit: the sets go to disk at once, and a shrink is a copy
            out.pool[k] = std::move(s.pool);
            s.pool.clear();
            out.start[k] = std::move(s.start);
            s.start.assign(1, 0);
            s.table = ShardTable();
        }
        return out;
    }

private:
    struct alignas(128) Shard {
        ShardLock m;
        ShardTable table;
        BigVector<int32_t> pool;
        BigVector<uint32_t> start{0};
    };
    std::array<Shard, SHARDS> shards;
};

uint64_t hashInts(const int32_t* p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ n;
    for (size_t i = 0; i < n; i++) { h ^= (uint64_t)(uint32_t)p[i] + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2); h *= 0xBF58476D1CE4E5B9ULL; }
    return h ^ (h >> 29);
}

uint64_t mixEdge(uint64_t h, uint8_t sym, int32_t cls) {
    h ^= ((uint64_t)sym << 32 | (uint32_t)cls) * 0x9E3779B97F4A7C15ULL;
    h *= 0xBF58476D1CE4E5B9ULL;
    return h ^ (h >> 29);
}

constexpr uint64_t HASH_ACCEPT = 0x51ED270B27EB0A5FULL;
constexpr uint64_t HASH_REJECT = 0x2545F4914F6CDD1DULL;

// canAcceptIn[k][q]: some word of length exactly k leads q to accept
std::vector<std::vector<char>> acceptLengths(const Dfa& lang, int maxLen) {
    std::vector<std::vector<char>> can(maxLen + 1, std::vector<char>(lang.size(), 0));
    for (size_t q = 0; q < lang.size(); q++) can[0][q] = lang.accept[q];
    for (int k = 1; k <= maxLen; k++)
        for (size_t q = 0; q < lang.size(); q++)
            for (int a = 0; a < SYMBOLS; a++) { int32_t t = lang.next[q][a]; if (t >= 0 && can[k - 1][t]) { can[k][q] = 1; break; } }
    return can;
}

// The width-W words of a dense language, as a layered DFA.
SDfa restrictLength(const Dfa& d, int W) {
    auto can = acceptLengths(d, W);
    if (!can[W][d.start]) return SDfa::emptyLanguage();
    SDfa out;
    std::unordered_map<uint64_t, int32_t> id;
    std::vector<std::pair<int32_t, int>> st;
    auto intern = [&](int32_t q, int pos) {
        uint64_t key = (uint64_t)(uint32_t)q << 16 | (uint64_t)pos;
        auto it = id.find(key);
        if (it != id.end()) return it->second;
        int32_t v = (int32_t)st.size();
        id.emplace(key, v);
        st.push_back({q, pos});
        out.acc.push_back(pos == W && d.accept[q]);
        return v;
    };
    intern(d.start, 0);
    for (size_t v = 0; v < st.size(); v++) {
        auto [q, pos] = st[v];
        if (pos < W)
            for (int a = 0; a < SYMBOLS; a++) {
                int32_t t = d.next[q][a];
                if (t < 0 || !can[W - pos - 1][t]) continue;
                int32_t nv = intern(t, pos + 1);
                out.sym.push_back((uint8_t)a);
                out.tgt.push_back(nv);
            }
        out.off.push_back(out.sym.size());
    }
    return out;
}

SDfa minimizeAcyclic(const SDfa& d) {
    size_t n = d.size();
    std::vector<int32_t> order{d.start};
    std::vector<char> seen(n, 0);
    seen[d.start] = 1;
    for (size_t i = 0; i < order.size(); i++)
        for (uint64_t e = d.off[order[i]]; e < d.off[order[i] + 1]; e++) if (!seen[d.tgt[e]]) { seen[d.tgt[e]] = 1; order.push_back(d.tgt[e]); }
    std::vector<char>().swap(seen);
    std::vector<int32_t> cls(n, -1), rep;
    IdTable table;
    for (size_t i = order.size(); i-- > 0;) {
        int32_t v = order[i];
        bool useful = d.acc[v];
        uint64_t h = d.acc[v] ? HASH_ACCEPT : HASH_REJECT;
        for (uint64_t e = d.off[v]; e < d.off[v + 1]; e++) {
            int32_t c = cls[d.tgt[e]];
            if (c < 0) continue;
            useful = true;
            h = mixEdge(h, d.sym[e], c);
        }
        if (!useful) continue;
        auto sameAs = [&](int32_t c) {
            int32_t r = rep[c];
            if (d.acc[r] != d.acc[v]) return false;
            uint64_t a = d.off[r], ae = d.off[r + 1], b = d.off[v], be = d.off[v + 1];
            while (true) {
                while (a < ae && cls[d.tgt[a]] < 0) a++;
                while (b < be && cls[d.tgt[b]] < 0) b++;
                if (a == ae || b == be) return a == ae && b == be;
                if (d.sym[a] != d.sym[b] || cls[d.tgt[a]] != cls[d.tgt[b]]) return false;
                a++;
                b++;
            }
        };
        cls[v] = table.findOrInsert(h, sameAs, [&]() { rep.push_back(v); return (int32_t)rep.size() - 1; });
    }
    if (cls[d.start] < 0) return SDfa::emptyLanguage();
    SDfa out;
    out.acc.resize(rep.size());
    for (size_t c = 0; c < rep.size(); c++) {
        int32_t r = rep[c];
        out.acc[c] = d.acc[r];
        for (uint64_t e = d.off[r]; e < d.off[r + 1]; e++) {
            int32_t t = cls[d.tgt[e]];
            if (t < 0) continue;
            out.sym.push_back(d.sym[e]);
            out.tgt.push_back(t);
        }
        out.off.push_back(out.sym.size());
    }
    out.start = cls[d.start];
    return out;
}

void writeAll(FILE* f, const void* data, size_t bytes, const char* what) {
    const char* p = static_cast<const char*>(data);
    while (bytes) {
        size_t chunk = std::min(bytes, IO_CHUNK);
        if (fwrite(p, 1, chunk, f) != chunk) fail(std::string("write failed (") + what + "); is the disk full?");
        p += chunk;
        bytes -= chunk;
    }
}

void readAll(FILE* f, void* data, size_t bytes, const char* what) {
    char* p = static_cast<char*>(data);
    while (bytes) {
        size_t chunk = std::min(bytes, IO_CHUNK);
        if (fread(p, 1, chunk, f) != chunk) fail(std::string("read failed (") + what + ")");
        p += chunk;
        bytes -= chunk;
    }
}

template <class T>
void writeValue(FILE* f, const T& v, const char* what) { writeAll(f, &v, sizeof v, what); }
template <class T>
T readValue(FILE* f, const char* what) { T v; readAll(f, &v, sizeof v, what); return v; }

// The transducer's output layers in a scratch file, each as acc[n], off[n+1] (uint32), sym[e],
// tgt[e] (local ids in the next layer); writeLayer() streams them there straight from the tasks' buffers.
struct DiskSink {
    FILE* f = nullptr;
    bool isEmpty = false;
    struct LayerAt { int64_t pos; uint64_t states, edges; };
    std::vector<LayerAt> layers;
    void empty() { isEmpty = true; }
};

// One layer of a layered DFA: the states after d symbols, with edges into the next layer (local ids).
struct Layer {
    RawVector<uint8_t> acc, sym;
    RawVector<uint32_t> off{0};
    RawVector<int32_t> tgt;
    size_t size() const { return acc.size(); }
};

// Files of one run: <scratch>.<n> for each row automaton and raw transducer output. Files a killed run
// left behind are removed when the next run with the same --scratch starts.
class ScratchFiles {
public:
    explicit ScratchFiles(std::string base) : base(std::move(base)) {}
    std::string fresh() { return base + "." + std::to_string(next++); }
    void removeLeftovers() const {
        namespace fs = std::filesystem;
        const fs::path p(base);
        const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
        const std::string prefix = p.filename().string() + ".";
        std::error_code error;
        for (const auto& entry : fs::directory_iterator(dir, error)) {
            const std::string name = entry.path().filename().string();
            if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
            if (!std::all_of(name.begin() + prefix.size(), name.end(), [](char ch) { return ch >= '0' && ch <= '9'; }))
                continue;
            fs::remove(entry.path(), error);
        }
    }

private:
    std::string base;
    uint64_t next = 0;
};

// A layered DFA of width-W words kept in a file and read one layer at a time, so a row never has to fit in
// memory: every edge goes from layer d to layer d + 1, and states and targets are numbered within their layer.
// Layers may be written in any order. The file is deleted with the object.
class LayeredDfa {
public:
    int32_t start = 0;  // a state of layer 0

    LayeredDfa() = default;
    explicit LayeredDfa(std::string file) : path(std::move(file)) {
        f = fopen(path.c_str(), "w+b");
        if (!f) fail("cannot open scratch file " + path);
    }
    LayeredDfa(const LayeredDfa&) = delete;
    LayeredDfa& operator=(const LayeredDfa&) = delete;
    LayeredDfa(LayeredDfa&& o) noexcept { take(o); }
    LayeredDfa& operator=(LayeredDfa&& o) noexcept {
        if (this != &o) {
            reset();
            take(o);
        }
        return *this;
    }
    ~LayeredDfa() { reset(); }

    void reset() {  // deletes the file
        if (f) {
            fclose(f);
            std::remove(path.c_str());
            f = nullptr;
        }
        layers.clear();
        start = 0;
        symbols = 0;
    }
    size_t depth() const { return layers.size(); }
    uint64_t statesAt(size_t d) const { return d < layers.size() ? layers[d].states : 0; }
    uint64_t size() const {
        uint64_t n = 0;
        for (const Info& l : layers) n += l.states;
        return n;
    }
    uint64_t edges() const {
        uint64_t e = 0;
        for (const Info& l : layers) e += l.edges;
        return e;
    }
    uint64_t symbolsUsed() const { return symbols; }  // bit s: some edge reads symbol s

    void put(size_t d, const uint8_t* acc, const uint32_t* off, const uint8_t* sym, const int32_t* tgt, uint64_t n) {
        const uint64_t e = off[n];
        if (FSEEK(f, 0, SEEK_END) != 0) fail("scratch file seek failed");
        if (d >= layers.size()) layers.resize(d + 1);
        layers[d] = {FTELL(f), n, e};
        writeAll(f, acc, n, "row automaton");
        writeAll(f, off, 4 * (n + 1), "row automaton");
        writeAll(f, sym, e, "row automaton");
        writeAll(f, tgt, 4 * e, "row automaton");
        for (uint64_t x = 0; x < e; x++) symbols |= 1ULL << sym[x];
    }
    void put(size_t d, const Layer& l) { put(d, l.acc.data(), l.off.data(), l.sym.data(), l.tgt.data(), l.size()); }

    // layer d (empty past the last layer)
    void get(size_t d, Layer& l) const {
        const uint64_t n = statesAt(d), e = d < layers.size() ? layers[d].edges : 0;
        l.acc.resize(n);
        l.off.resize(n + 1);
        l.off[0] = 0;
        l.sym.resize(e);
        l.tgt.resize(e);
        if (n == 0) return;
        if (FSEEK(f, layers[d].pos, SEEK_SET) != 0) fail("scratch file seek failed");
        readAll(f, l.acc.data(), n, "row automaton");
        readAll(f, l.off.data(), 4 * (n + 1), "row automaton");
        readAll(f, l.sym.data(), e, "row automaton");
        readAll(f, l.tgt.data(), 4 * e, "row automaton");
    }

    LayeredDfa copy(std::string file) const {
        LayeredDfa out(std::move(file));
        Layer l;
        for (size_t d = 0; d < depth(); d++) {
            get(d, l);
            out.put(d, l);
        }
        out.start = start;
        return out;
    }

    static LayeredDfa emptyLanguage(std::string file) {
        LayeredDfa out(std::move(file));
        const uint8_t acc = 0;
        const uint32_t off[2] = {0, 0};
        out.put(0, &acc, off, nullptr, nullptr, 1);
        return out;
    }

private:
    struct Info { int64_t pos = 0; uint64_t states = 0, edges = 0; };
    FILE* f = nullptr;
    std::string path;
    std::vector<Info> layers;
    uint64_t symbols = 0;

    void take(LayeredDfa& o) {
        f = o.f;
        path = std::move(o.path);
        layers = std::move(o.layers);
        start = o.start;
        symbols = o.symbols;
        o.f = nullptr;
        o.layers.clear();
    }
};

// A small in-memory layered DFA (the first rows) as a LayeredDfa, its states renumbered layer by layer.
LayeredDfa toLayered(const SDfa& s, std::string file) {
    LayeredDfa out(std::move(file));
    std::vector<int32_t> local(s.size(), -1), layer{s.start}, next;
    local[s.start] = 0;
    Layer l;
    for (size_t d = 0; !layer.empty(); d++) {
        next.clear();
        l.acc.clear();
        l.sym.clear();
        l.tgt.clear();
        l.off.assign(1, 0);
        for (int32_t v : layer) {
            l.acc.push_back(s.acc[v]);
            for (uint64_t e = s.off[v]; e < s.off[v + 1]; e++) {
                int32_t t = s.tgt[e];
                if (local[t] < 0) {
                    local[t] = (int32_t)next.size();
                    next.push_back(t);
                }
                l.sym.push_back(s.sym[e]);
                l.tgt.push_back(local[t]);
            }
            l.off.push_back((uint32_t)l.sym.size());
        }
        out.put(d, l);
        layer.swap(next);
    }
    out.start = 0;
    return out;
}

// The words Lookahead::keep() keeps, as a minimal DFA over a small frontier alphabet (Lookahead::buildFilter).
struct WindowFilter {
    std::array<int8_t, 64> index;  // symbol -> letter, -1 outside the alphabet
    int m = 0;
    std::vector<int32_t> next;  // state * m + letter
    std::vector<uint8_t> acc;
    int32_t start = 0, dead = 0;
    size_t states = 0;
};

// One row of the transducer over a layered DFA, layer by layer into the sink. Each layer is a subset
// construction: every transducer state of the layer is expanded once (in parallel), then every subset state
// collects its successor sets per output symbol (in parallel); new states and sets of the next layer go to
// sharded tables and are numbered densely once the layer is done. With a window filter each subset state also
// carries the filter's state (as a last, negative element -(state + 1) of its set), and an edge that completes a
// bad window is never made: the row comes out already pruned. A symbol outside the filter's alphabet sets
// *uncovered (the caller then builds the row without the filter).
constexpr size_t EXPAND_CHUNK = 1 << 12;  // transducer states per task
constexpr size_t SUBSET_CHUNK = 1 << 12;  // subset states per task
constexpr size_t INSERTION_SORT_MAX = 32;
constexpr size_t RECORDS_AHEAD = 8, OVERFLOW_AHEAD = 3;  // sets prefetched ahead in the subset phase
constexpr size_t MINIMIZE_CHUNK = 1 << 14;  // raw states per task when minimizing

// A transducer state's moves. The subset phase visits states in no useful order, so the record holds up to two
// moves itself (a state has 1.3 to 1.5 on average) and costs one cache miss; a state with more keeps them all in
// its expansion chunk's overflow. Packed: after the states themselves these are a layer's largest array.
struct __attribute__((packed)) Move {
    uint32_t tgt;  // interned id, then dense id in the next layer
    uint8_t sym;
};
struct __attribute__((packed)) StateMoves {
    uint32_t a, b;  // targets; for an overflowing state its first move in the overflow and their number
    uint16_t symA : 6;
    uint16_t symB : 6;
    uint16_t accepting : 1;
    uint16_t kind : 2;  // the number of moves, or OVERFLOWING
};
constexpr unsigned OVERFLOWING = 3;
static_assert(sizeof(StateMoves) == 10 && sizeof(Move) == 5, "moves and their records should pack");
static_assert(SYMBOLS <= 1 << 6, "a symbol fits a record");

struct LayerOutput {  // one task's share of a layer, in subset-state order
    std::vector<uint8_t> acc, degree, sym;
    std::vector<uint32_t> tgt;  // interned ids until the next layer is numbered
};

// targets from interned ids to the next layer's dense ones
void numberTargets(std::vector<LayerOutput>& parts, const ShardOffsets& next, Workers& workers) {
    workers.forRange(parts.size(), 1, [&](size_t b, size_t e) {
        for (size_t p = b; p < e; p++) for (auto& t : parts[p].tgt) t = (uint32_t)next.dense(t);
    });
}

// frees the parts as it goes
void writeParts(std::vector<LayerOutput>& parts, DiskSink& sink) {
    uint64_t n = 0, e = 0;
    for (const auto& part : parts) {
        n += part.acc.size();
        e += part.sym.size();
    }
    if (e > UINT32_MAX) fail("a layer has too many edges for 32-bit offsets");
    sink.layers.push_back({FTELL(sink.f), n, e});
    for (const auto& part : parts) writeAll(sink.f, part.acc.data(), part.acc.size(), "scratch");
    uint32_t edges = 0;
    writeValue(sink.f, edges, "scratch");
    std::vector<uint32_t> off;
    for (auto& part : parts) {
        off.resize(part.degree.size());
        for (size_t i = 0; i < off.size(); i++) off[i] = edges += part.degree[i];
        writeAll(sink.f, off.data(), 4 * off.size(), "scratch");
        std::vector<uint8_t>().swap(part.degree);
        std::vector<uint8_t>().swap(part.acc);
    }
    for (auto& part : parts) {
        writeAll(sink.f, part.sym.data(), part.sym.size(), "scratch");
        std::vector<uint8_t>().swap(part.sym);
    }
    for (auto& part : parts) {
        writeAll(sink.f, part.tgt.data(), 4 * part.tgt.size(), "scratch");
        std::vector<uint32_t>().swap(part.tgt);
    }
}

void writeLayer(std::vector<LayerOutput>& parts, const ShardOffsets& next, DiskSink& sink, Workers& workers) {
    numberTargets(parts, next, workers);
    writeParts(parts, sink);
}

// A scratch file holding one layer's data between the phase that makes it and the phase that reads it back
// in pieces (from many threads), so the data does not take memory meanwhile. Emptied before each reuse,
// deleted with the object.
class SpillFile {
public:
    explicit SpillFile(std::string path) : path(std::move(path)) { reset(); }
    SpillFile(const SpillFile&) = delete;
    SpillFile& operator=(const SpillFile&) = delete;
    ~SpillFile() {
        if (f) fclose(f);
        std::remove(path.c_str());
    }
    void reset() {
        std::lock_guard<std::mutex> lock(m);
        if (f) fclose(f);
        f = fopen(path.c_str(), "w+b");
        if (!f) fail("cannot open scratch file " + path);
        end = 0;
    }
    void append(const void* data, size_t bytes) {
        if (bytes == 0) return;
        std::lock_guard<std::mutex> lock(m);
        if (FSEEK(f, (int64_t)end, SEEK_SET) != 0) fail("cannot seek in scratch file " + path);
        writeAll(f, data, bytes, "scratch");
        end += bytes;
    }
    void read(uint64_t at, void* data, size_t bytes) {
        if (bytes == 0) return;
        std::lock_guard<std::mutex> lock(m);
        if (FSEEK(f, (int64_t)at, SEEK_SET) != 0) fail("cannot seek in scratch file " + path);
        readAll(f, data, bytes, "scratch");
    }

private:
    std::string path;
    FILE* f = nullptr;
    uint64_t end = 0;
    std::mutex m;
};

// A layer's transducer states on disk in dense order; the expansion reads them back a chunk at a time.
class SpilledStates {
public:
    explicit SpilledStates(std::string path) : file(std::move(path)) {}
    void store(const std::vector<NState>& items) {
        Segmented<NState> all(items);
        store(all);
    }
    // takes the segments (in memory until spill()); their offsets stay with the caller
    void store(Segmented<NState>& items) {
        count = items.size();
        mem = std::move(items);
        inMemory = true;
    }
    // to disk, unless they are there already
    void spill() {
        if (!inMemory) return;
        inMemory = false;
        file.reset();
        for (auto& segment : mem.segment) {
            file.append(segment.data(), segment.size() * sizeof(NState));
            BigVector<NState>().swap(segment);
        }
    }
    size_t size() const { return count; }
    void read(size_t lo, size_t hi, std::vector<NState>& buf) {
        buf.resize(hi - lo);
        if (inMemory) {
            size_t i = lo;
            for (uint32_t k = mem.offsets.shardOf(lo); i < hi; k++) {
                size_t a = i - mem.offsets.start[k], m = std::min<size_t>(hi - i, mem.segment[k].size() - a);
                std::copy_n(mem.segment[k].data() + a, m, buf.data() + (i - lo));
                i += m;
            }
            return;
        }
        file.read(lo * sizeof(NState), buf.data(), (hi - lo) * sizeof(NState));
    }

private:
    SpillFile file;
    Segmented<NState> mem;
    bool inMemory = false;
    size_t count = 0;
};

// A layer's subset states on disk: the shards' pools one after another (so the sets lie in dense order), with
// the set offsets kept in memory (4 bytes a set) to find them. The subset phase reads back one run of
// consecutive sets at a time.
class SpilledSets {
public:
    explicit SpilledSets(std::string path) : file(std::move(path)) {}
    // takes `sets`; their members stay in memory or go to disk
    void store(SegmentedSets& sets, bool keep) {
        inMemory = keep;
        if (!keep) file.reset();
        offsets = sets.offsets;
        poolTotal = 0;
        for (uint32_t k = 0; k < SHARDS; k++) {
            base[k] = poolTotal;
            poolTotal += sets.pool[k].size();
            BigVector<int32_t>().swap(mem[k]);
            if (keep) mem[k] = std::move(sets.pool[k]);
            else file.append(sets.pool[k].data(), sets.pool[k].size() * sizeof(int32_t));
            BigVector<int32_t>().swap(sets.pool[k]);
            start[k] = std::move(sets.start[k]);
            BigVector<uint32_t>().swap(sets.start[k]);
        }
    }
    // forgets the members, which are no longer needed
    void drop() {
        for (auto& pool : mem) BigVector<int32_t>().swap(pool);
    }
    size_t size() const { return offsets.total(); }
    uint64_t poolSize() const { return poolTotal; }
    const ShardOffsets& shardOffsets() const { return offsets; }
    // where set d's members start among all members (d == size(): the end)
    uint64_t begin(uint64_t d) const {
        if (d >= size()) return poolTotal;
        const uint32_t k = offsets.shardOf(d);
        return base[k] + start[k][d - offsets.start[k]];
    }
    uint32_t length(uint64_t d) const {
        const uint32_t k = offsets.shardOf(d);
        const uint64_t j = d - offsets.start[k];
        return start[k][j + 1] - start[k][j];
    }
    void lengths(uint64_t lo, uint64_t hi, std::vector<uint32_t>& at) const {
        uint32_t sum = 0;
        uint64_t i = lo;
        for (uint32_t k = offsets.shardOf(lo); i < hi; k++)
            for (uint64_t j = i - offsets.start[k]; i < hi && i < offsets.start[k + 1]; j++, i++) at.push_back(sum += start[k][j + 1] - start[k][j]);
    }
    // the members of sets lo..hi-1, in order
    void read(uint64_t lo, uint64_t hi, std::vector<int32_t>& buf) {
        const uint64_t a = begin(lo), b = begin(hi);
        buf.resize(b - a);
        if (!inMemory) {
            file.read(a * sizeof(int32_t), buf.data(), (b - a) * sizeof(int32_t));
            return;
        }
        uint64_t i = a;
        for (uint32_t k = a < b ? offsets.shardOf(lo) : 0; i < b; k++) {
            uint64_t x = i - base[k], m = std::min<uint64_t>(b - i, mem[k].size() - x);
            std::copy_n(mem[k].data() + x, m, buf.data() + (i - a));
            i += m;
        }
    }

private:
    SpillFile file;
    std::array<BigVector<int32_t>, SHARDS> mem;
    bool inMemory = false;
    ShardOffsets offsets;
    std::array<BigVector<uint32_t>, SHARDS> start;
    std::array<uint64_t, SHARDS> base{};
    uint64_t poolTotal = 0;
};

void transduceLayered(const std::vector<Orientation>& oris, const LayeredDfa& in, DiskSink& sink, Workers& workers,
                      const WindowFilter* filter, std::atomic<bool>& uncovered, ScratchFiles& files) {
    // every transducer state of a layer has read the same number of input columns: its q is a state of the
    // input layer `inputDepth` (or a flush state after the last column)
    Layer input;
    size_t inputDepth = 0;
    in.get(0, input);
    auto expand = [&](const NState& s, std::vector<std::pair<int, NState>>& buf) {
        buf.clear();
        if (s.q >= 0) {
            if ((size_t)s.q >= input.size()) fail("a transducer state lies outside its input layer");
            for (uint32_t e = input.off[s.q]; e < input.off[s.q + 1]; e++)
                stepColumn(oris, s, input.sym[e], input.tgt[e], buf);
        }
        flushStep(s, s.q >= 0 && input.acc[s.q], buf);
    };
    auto isAccept = [&](const NState& s) { return s.q == FLUSH_BASE - 3; };
    auto order = [](const NState& a, const NState& b) {
        return std::make_tuple(a.q, (uint32_t)a.cap, (uint32_t)a.win, a.pend) <
               std::make_tuple(b.q, (uint32_t)b.cap, (uint32_t)b.win, b.pend);
    };

    // the first LEFT_REACH columns produce no output
    std::vector<NState> cur{NState{in.start, 0, 0, 0}};
    std::vector<std::pair<int, NState>> buf;
    for (int k = 0; k < LEFT_REACH; k++) {
        std::vector<NState> nxt;
        for (auto& s : cur) { expand(s, buf); for (auto& [sy, t] : buf) if (sy == -1) nxt.push_back(t); }
        std::sort(nxt.begin(), nxt.end(), order);
        nxt.erase(std::unique(nxt.begin(), nxt.end()), nxt.end());
        cur.swap(nxt);
        in.get(++inputDepth, input);
    }
    if (cur.empty()) { sink.empty(); return; }

    // the current layer: its transducer states, and its subset states as sets of their ids
    std::vector<int32_t> first(cur.size());
    for (size_t i = 0; i < cur.size(); i++) first[i] = (int32_t)i;
    if (filter) first.push_back(-(filter->start + 1));
    // between their phases, a layer's states and sets wait on disk unless they fit in memory: the peak is then one
    // layer's moves and hash tables, not those plus the states and sets
    SpilledStates nstates(files.fresh());
    nstates.store(cur);
    SpilledSets setsOf(files.fresh());
    {
        SegmentedSets firstSets(first);
        setsOf.store(firstSets, false);
    }

    // EXACT_WIDTH_STATS: the layer with the largest working set, the duplication of produced states, and the
    // time of each phase, one line per row
    const bool stats = std::getenv("EXACT_WIDTH_STATS") != nullptr;
    struct Worst { uint64_t bytes = 0, states = 0, moves = 0, distinct = 0, sets = 0, pool = 0, edges = 0; size_t layer = 0; } worst;
    double expandSeconds = 0, subsetSeconds = 0, writeSeconds = 0;
    uint64_t allMoves = 0, allDistinct = 0;
    size_t layerIndex = 0;
    auto clock = [] { return std::chrono::steady_clock::now(); };
    auto seconds = [](auto a, auto b) { return std::chrono::duration<double>(b - a).count(); };

    Background writer;  // writes a layer's output while the next layer is expanded
    while (true) {
        const auto tExpand = clock();
        // every transducer state's moves, with targets as ids of the next layer
        size_t n = nstates.size(), chunks = (n + EXPAND_CHUNK - 1) / EXPAND_CHUNK;
        std::vector<std::vector<Move>> overflow(chunks);
        RawVector<StateMoves> records(n);
        auto nextStates = std::make_unique<ShardedIds<NState, NStateHash>>(n);
        workers.forRange(chunks, 1, [&](size_t b, size_t e) {
            std::vector<std::pair<int, NState>> local;
            std::vector<Move> chunk, more;
            std::vector<uint32_t> ends;  // where each state's moves end in `chunk`
            std::vector<NState> states, prod;
            std::vector<uint64_t> hashes;
            Buckets bk;
            for (size_t c = b; c < e; c++) {
                chunk.clear();
                ends.clear();
                prod.clear();
                hashes.clear();
                const size_t lo = c * EXPAND_CHUNK, hi = std::min(n, (c + 1) * EXPAND_CHUNK);
                nstates.read(lo, hi, states);
                for (size_t id = lo; id < hi; id++) {
                    const NState& from = states[id - lo];
                    expand(from, local);
                    records[id].accepting = isAccept(from);
                    for (auto& [sy, t] : local) {
                        if (sy < 0) continue;
                        chunk.push_back(Move{0, (uint8_t)sy});
                        prod.push_back(t);
                        hashes.push_back(NStateHash{}(t));
                    }
                    ends.push_back((uint32_t)chunk.size());
                }
                nextStates->internBatch(prod, hashes, bk, (uint32_t)(c * 37), [&](uint32_t i, uint32_t id) { chunk[i].tgt = id; });
                more.clear();
                uint32_t from = 0;
                for (size_t id = lo; id < hi; id++) {
                    const uint32_t to = ends[id - lo], count = to - from;
                    StateMoves& r = records[id];
                    if (count >= OVERFLOWING) {
                        r.kind = OVERFLOWING;
                        r.a = (uint32_t)more.size();
                        r.b = count;
                        r.symA = r.symB = 0;
                        more.insert(more.end(), chunk.begin() + from, chunk.begin() + to);
                    } else {
                        r.kind = (uint16_t)count;
                        r.a = count > 0 ? chunk[from].tgt : 0;
                        r.symA = count > 0 ? chunk[from].sym : 0;
                        r.b = count > 1 ? chunk[from + 1].tgt : 0;
                        r.symB = count > 1 ? chunk[from + 1].sym : 0;
                    }
                    from = to;
                }
                overflow[c].assign(more.begin(), more.end());  // at its exact size
            }
        });
        // the subset phase needs only this layer's moves: the next layer's states replace this layer's on disk
        ShardOffsets followingOffsets;
        {
            Segmented<NState> following = nextStates->finish(false);
            nextStates.reset();
            followingOffsets = following.offsets;
            nstates.store(following);
            if (!fits(setsOf.poolSize() * SUBSET_BYTES_PER_MEMBER + setsOf.size() * SUBSET_BYTES_PER_SET)) nstates.spill();
        }
        in.get(++inputDepth, input);
        std::atomic<uint64_t> moveTotal{0};
        const auto tSubset = clock();
        workers.forRange(chunks, 1, [&](size_t b, size_t e) {
            uint64_t moves = 0;
            for (size_t c = b; c < e; c++) {
                for (size_t id = c * EXPAND_CHUNK; id < std::min(n, (c + 1) * EXPAND_CHUNK); id++) {
                    StateMoves& r = records[id];
                    if (r.kind == OVERFLOWING) continue;
                    if (r.kind > 0) r.a = (uint32_t)followingOffsets.dense(r.a);
                    if (r.kind > 1) r.b = (uint32_t)followingOffsets.dense(r.b);
                    moves += r.kind;
                }
                for (auto& m : overflow[c]) m.tgt = (uint32_t)followingOffsets.dense(m.tgt);
                moves += overflow[c].size();
            }
            moveTotal += moves;
        });

        // every subset state's successor set per symbol
        size_t sets = setsOf.size(), parts = (sets + SUBSET_CHUNK - 1) / SUBSET_CHUNK;
        std::vector<LayerOutput> out(parts);
        auto nextSets = std::make_unique<ShardedSets>(sets, setsOf.poolSize());
        workers.forRange(parts, 1, [&](size_t b, size_t e) {
            std::vector<uint64_t> keys;  // symbol << 32 | target, of every member's moves
            std::vector<int32_t> succ;
            std::vector<int32_t> members;  // the members of this run of sets, read back from disk
            std::vector<int32_t> lpool;
            std::vector<uint32_t> lat;
            std::vector<uint64_t> lhash;
            Buckets bk;
            size_t runFirst = 0, runEnd = 0;
            std::vector<uint32_t> runAt;  // where each set of the run starts in `members`
            auto setAt = [&](size_t d) -> std::span<const int32_t> {
                return {members.data() + runAt[d - runFirst], (size_t)(runAt[d - runFirst + 1] - runAt[d - runFirst])};
            };
            // members are scattered over the layer: fetch the records of a set a few ahead, and an overflowing
            // state's moves when its set is next (a negative last element is the filter's state)
            auto prefetchRecords = [&](size_t d) {
                if (d >= runEnd) return;
                for (int32_t id : setAt(d)) if (id >= 0) __builtin_prefetch(&records[id]);
            };
            auto prefetchOverflow = [&](size_t d) {
                if (d >= runEnd) return;
                for (int32_t id : setAt(d))
                    if (id >= 0 && records[id].kind == OVERFLOWING)
                        __builtin_prefetch(overflow[id / EXPAND_CHUNK].data() + records[id].a);
            };
            for (size_t p = b; p < e; p++) {
                LayerOutput& o = out[p];
                runFirst = p * SUBSET_CHUNK;
                runEnd = std::min(sets, (p + 1) * SUBSET_CHUNK);
                setsOf.read(runFirst, runEnd, members);
                runAt.assign(1, 0);
                setsOf.lengths(runFirst, runEnd, runAt);
                lpool.clear(); lhash.clear(); lat.assign(1, 0);
                for (size_t k = 0; k < RECORDS_AHEAD; k++) prefetchRecords(runFirst + k);
                for (size_t d = runFirst; d < runEnd; d++) {
                    prefetchRecords(d + RECORDS_AHEAD);
                    prefetchOverflow(d + OVERFLOW_AHEAD);
                    bool acc = false;
                    keys.clear();
                    std::span<const int32_t> set = setAt(d);
                    size_t end = set.size();
                    int32_t state = 0;  // the filter's
                    if (filter) state = -set[--end] - 1;
                    for (size_t i = 0; i < end; i++) {
                        const StateMoves r = records[set[i]];
                        if (r.accepting) acc = true;
                        if (r.kind == OVERFLOWING) {
                            const Move* m = overflow[set[i] / EXPAND_CHUNK].data() + r.a;
                            for (uint32_t x = 0; x < r.b; x++) keys.push_back((uint64_t)m[x].sym << 32 | m[x].tgt);
                            continue;
                        }
                        if (r.kind > 0) keys.push_back((uint64_t)r.symA << 32 | r.a);
                        if (r.kind > 1) keys.push_back((uint64_t)r.symB << 32 | r.b);
                    }
                    if (keys.size() <= INSERTION_SORT_MAX) {
                        uint64_t* kp = keys.data();
                        for (size_t i = 1, nk = keys.size(); i < nk; i++) {
                            uint64_t x = kp[i];
                            size_t j = i;
                            for (; j > 0 && kp[j - 1] > x; j--) kp[j] = kp[j - 1];
                            kp[j] = x;
                        }
                    } else {
                        std::sort(keys.begin(), keys.end());
                    }
                    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
                    uint8_t degree = 0;
                    for (size_t g = 0; g < keys.size();) {
                        const int a = (int)(keys[g] >> 32);
                        succ.clear();
                        for (; g < keys.size() && (int)(keys[g] >> 32) == a; g++) succ.push_back((int32_t)(uint32_t)keys[g]);
                        if (filter) {
                            int letter = filter->index[a];
                            if (letter < 0) { uncovered = true; continue; }
                            int32_t next = filter->next[(size_t)state * filter->m + letter];
                            if (next == filter->dead) continue;
                            succ.push_back(-(next + 1));
                        }
                        o.sym.push_back((uint8_t)a);
                        o.tgt.push_back(0);
                        lpool.insert(lpool.end(), succ.begin(), succ.end());
                        lat.push_back((uint32_t)lpool.size());
                        lhash.push_back(hashInts(succ.data(), succ.size()));
                        degree++;
                    }
                    o.acc.push_back(acc && (!filter || filter->acc[state]));
                    o.degree.push_back(degree);
                }
                nextSets->internBatch(lpool, lat, lhash, bk, (uint32_t)(p * 37), [&](uint32_t i, uint32_t id) { o.tgt[i] = id; });
            }
        });
        std::vector<std::vector<Move>>().swap(overflow);
        RawVector<StateMoves>().swap(records);
        const auto tWrite = clock();
        if (stats) {
            uint64_t pool = setsOf.poolSize(), edges = 0;
            for (const auto& part : out) edges += part.sym.size();
            // bytes of this layer's main structures: states, moves, produced states, sets, raw output
            const uint64_t bytes = n * (sizeof(NState) + sizeof(StateMoves)) + nstates.size() * sizeof(NState) +
                                   pool * 4 + sets * 8 + edges * 5 + sets * 2;
            if (bytes > worst.bytes) worst = {bytes, n, moveTotal, nstates.size(), sets, pool, edges, layerIndex};
            allMoves += moveTotal;
            allDistinct += nstates.size();
            expandSeconds += seconds(tExpand, tSubset);
            subsetSeconds += seconds(tSubset, tWrite);
        }
        bool last = nextSets->empty();
        {
            SegmentedSets produced = nextSets->finish();
            nextSets.reset();
            setsOf.drop();  // this layer's sets are all read
            numberTargets(out, produced.offsets, workers);
            writer.start([parts = std::move(out), &sink]() mutable { writeParts(parts, sink); });
            // give up, in this order until the next expansion fits: writing meanwhile, the sets in memory, the states
            const uint64_t need = nstates.size() * EXPAND_BYTES_PER_STATE;
            bool roomy = fits(need);
            if (!roomy) {
                writer.wait();
                roomy = fits(need);
            }
            setsOf.store(produced, roomy);
            if (!roomy && !fits(need)) nstates.spill();
        }
        if (stats) writeSeconds += seconds(tWrite, clock());
        layerIndex++;
        workers.progress("build", inputDepth, in.depth() - 1);
        if (last) break;
    }
    writer.wait();
    if (stats)
        std::cerr << "    stats: largest layer " << worst.layer << " ~" << worst.bytes / (1 << 20) << " MB (states "
                  << worst.states << ", moves " << worst.moves << ", produced " << worst.distinct << ", sets "
                  << worst.sets << ", set pool " << worst.pool << ", raw edges " << worst.edges << "); moves per "
                  << "produced state " << (allDistinct ? (double)allMoves / (double)allDistinct : 0.0)
                  << "; seconds expand+intern " << expandSeconds << ", subsets+intern " << subsetSeconds
                  << ", write " << writeSeconds << "\n" << std::flush;
}

// The next row's minimal DFA without holding the raw one in memory. Every accepted word has length W, so
// states of different layers are never equivalent: minimizing each layer against the already minimized
// next layer, last layer first, gives exactly the minimal DFA.
LayeredDfa minimizeFromDisk(DiskSink& sink, const std::string& raw, std::string file, Workers& workers);

LayeredDfa advanceRow(const std::vector<Orientation>& oris, const LayeredDfa& in, ScratchFiles& files, Workers& workers,
                      const WindowFilter* filter = nullptr, bool* uncovered = nullptr) {
    DiskSink sink;
    const std::string raw = files.fresh();
    sink.f = fopen(raw.c_str(), "w+b");
    if (!sink.f) fail("cannot open scratch file " + raw);
    auto t0 = std::chrono::steady_clock::now();
    std::atomic<bool> missed{false};
    transduceLayered(oris, in, sink, workers, filter, missed, files);
    if (uncovered) *uncovered = missed;
    auto t1 = std::chrono::steady_clock::now();
    LayeredDfa out = minimizeFromDisk(sink, raw, files.fresh(), workers);
    auto t2 = std::chrono::steady_clock::now();
    std::cerr << "    seconds: transduce " << std::chrono::duration<double>(t1 - t0).count() << " minimize "
              << std::chrono::duration<double>(t2 - t1).count() << "\n" << std::flush;
    return out;
}

// The minimal DFA of the raw layers in a scratch file (each layer's targets are local ids in the next layer),
// minimized last layer first, each minimized layer written straight to `file`; deletes the raw file.
LayeredDfa minimizeFromDisk(DiskSink& sink, const std::string& raw, std::string file, Workers& workers) {
    if (sink.isEmpty) {
        fclose(sink.f);
        std::remove(raw.c_str());
        return LayeredDfa::emptyLanguage(std::move(file));
    }
    size_t L = sink.layers.size();
    const std::string name = file;
    LayeredDfa out(std::move(file));
    RawVector<int32_t> clsNext;
    // a raw layer is read while the one after it is minimized, and a minimized one written while the one before it
    // is, as far as memory allows
    Layer raws[2], mins[2];
    auto readRaw = [&](size_t d, Layer& l) {
        const auto [pos, n, e] = sink.layers[d];
        if (FSEEK(sink.f, pos, SEEK_SET) != 0) fail("scratch file seek failed");
        refit(l.acc, n);
        refit(l.off, n + 1);
        refit(l.sym, e);
        refit(l.tgt, e);
        readAll(sink.f, l.acc.data(), n, "scratch");
        readAll(sink.f, l.off.data(), 4 * (n + 1), "scratch");
        readAll(sink.f, l.sym.data(), e, "scratch");
        readAll(sink.f, l.tgt.data(), 4 * e, "scratch");
    };
    auto layerBytes = [](uint64_t n, uint64_t e) { return 5 * (n + e); };
    size_t held = SIZE_MAX;  // the layer raws[d & 1] holds, or is being read into
    Background writer, reader;
    size_t lastClasses = 0;  // sizes the next layer's tables: neighbouring layers have similar class counts
    for (size_t d = L; d-- > 0;) {
        Layer& rawLayer = raws[d & 1];
        reader.wait();
        if (held != d) {
            raws[(d + 1) & 1] = Layer();  // nothing was read ahead: only one raw layer is held
            readRaw(d, rawLayer);
        }
        const uint64_t n = sink.layers[d].states, e = sink.layers[d].edges;
        auto& acc = rawLayer.acc;
        auto& off = rawLayer.off;
        auto& sym = rawLayer.sym;
        auto& tgt = rawLayer.tgt;
        Layer& minLayer = mins[d & 1];
        auto& minAcc = minLayer.acc;
        auto& minOff = minLayer.off;
        auto& minSym = minLayer.sym;
        auto& minTgt = minLayer.tgt;
        // this layer's classes and tables still have to fit beside the layer read ahead
        constexpr uint64_t MINIMIZE_BYTES_PER_STATE = 24;
        if (d > 0 && fits(layerBytes(sink.layers[d - 1].states, sink.layers[d - 1].edges) + layerBytes(n, e) +
                          n * MINIMIZE_BYTES_PER_STATE)) {
            held = d - 1;
            reader.start([&, d] { readRaw(d - 1, raws[(d - 1) & 1]); });
        } else {
            raws[(d + 1) & 1] = Layer();  // the previous layer's buffers
        }
        // every target as a class of the next layer, or -1 where it leads nowhere: looked up once
        workers.forRange(e, MINIMIZE_CHUNK, [&](size_t b, size_t end) {
            const int32_t known = (int32_t)clsNext.size();
            for (size_t x = b; x < end; x++) tgt[x] = tgt[x] < known ? clsNext[tgt[x]] : -1;
        });
        RawVector<int32_t>().swap(clsNext);
        // states with the same acceptance and the same edges into the next layer's classes are one class;
        // classes are found in sharded tables (in parallel), then numbered densely shard by shard
        struct alignas(128) ClassShard {
            ShardLock m;
            ShardTable table;
            BigVector<int32_t> rep;
        };
        auto shards = std::make_unique<std::array<ClassShard, SHARDS>>();
        for (auto& sh : *shards) sh.table = ShardTable(perShard(std::min<size_t>(lastClasses, n)));
        auto classHash = [&](uint64_t v) {
            uint64_t h = acc[v] ? HASH_ACCEPT : HASH_REJECT;
            for (uint32_t x = off[v]; x < off[v + 1]; x++) if (tgt[x] >= 0) h = mixEdge(h, sym[x], tgt[x]);
            return h;
        };
        RawVector<int32_t> cls(n);  // the sparse class of each useful state, then its dense one; -1 for the rest
        workers.forRange(n, MINIMIZE_CHUNK, [&](size_t b, size_t end) {
            std::vector<uint64_t> hs; std::vector<uint32_t> vs; Buckets bk;
            for (uint64_t v = b; v < end; v++) {
                bool useful = acc[v];
                for (uint32_t x = off[v]; x < off[v + 1] && !useful; x++) useful = tgt[x] >= 0;
                if (!useful) {
                    cls[v] = -1;
                    continue;
                }
                hs.push_back(classHash(v));
                vs.push_back((uint32_t)v);
            }
            bk.build(hs);
            bk.each((uint32_t)(b / MINIMIZE_CHUNK * 37), [&](uint32_t k) -> ShardLock& { return (*shards)[k].m; }, [&](uint32_t k, const uint32_t* idx, uint32_t cnt) {
                ClassShard& sh = (*shards)[k];
                for (uint32_t i = 0; i < cnt; i++) sh.table.prefetchSlot(hs[idx[i]]);
                for (uint32_t i = 0; i < cnt; i++) if (int32_t id = sh.table.peek(hs[idx[i]]); id >= 0) __builtin_prefetch(&sh.rep[id]);
                for (uint32_t i = 0; i < cnt; i++) if (int32_t id = sh.table.peek(hs[idx[i]]); id >= 0) { __builtin_prefetch(&off[sh.rep[id]]); __builtin_prefetch(&acc[sh.rep[id]]); }
                for (uint32_t i = 0; i < cnt; i++) if (int32_t id = sh.table.peek(hs[idx[i]]); id >= 0) { __builtin_prefetch(&tgt[0] + off[sh.rep[id]]); __builtin_prefetch(&sym[0] + off[sh.rep[id]]); }
                for (uint32_t i = 0; i < cnt; i++) {
                    const uint32_t v = vs[idx[i]];
                    auto sameAs = [&](int32_t c) {
                        int32_t r = sh.rep[c];
                        if (acc[r] != acc[v]) return false;
                        uint32_t a = off[r], ae = off[r + 1], bb = off[v], be = off[v + 1];
                        while (true) {
                            while (a < ae && tgt[a] < 0) a++;
                            while (bb < be && tgt[bb] < 0) bb++;
                            if (a == ae || bb == be) return a == ae && bb == be;
                            if (sym[a] != sym[bb] || tgt[a] != tgt[bb]) return false;
                            a++;
                            bb++;
                        }
                    };
                    int32_t local = sh.table.findOrInsert(hs[idx[i]], sameAs, [&]() {
                        if (sh.rep.size() >= SHARD_LIMIT) fail("too many states in one layer for 32-bit ids");
                        makeRoom(sh.rep, 1);
                        sh.rep.push_back((int32_t)v);
                        return (int32_t)sh.rep.size() - 1;
                    }, [&](int32_t c) { return classHash((uint64_t)sh.rep[c]); });
                    cls[v] = (int32_t)((uint32_t)local << SHARD_BITS | k);
                }
            });
        });
        ShardOffsets ids;
        for (uint32_t k = 0; k < SHARDS; k++) ids.start[k + 1] = ids.start[k] + (*shards)[k].rep.size();
        Segmented<int32_t> rep;
        rep.offsets = ids;
        for (uint32_t k = 0; k < SHARDS; k++) rep.segment[k] = std::move((*shards)[k].rep);
        shards.reset();
        workers.forRange(n, MINIMIZE_CHUNK, [&](size_t b, size_t end) {
            for (size_t v = b; v < end; v++) if (cls[v] != -1) cls[v] = ids.dense((uint32_t)cls[v]);
        });
        // exact sizes first (edge counts per class, then their prefix sums), so the layer is filled in place
        size_t classes = rep.size();
        lastClasses = classes;
        refit(minAcc, classes);
        refit(minOff, classes + 1);
        minOff[0] = 0;
        workers.forRange(classes, MINIMIZE_CHUNK, [&](size_t b, size_t end) {
            for (size_t c = b; c < end; c++) {
                int32_t r = rep[c];
                minAcc[c] = acc[r];
                uint32_t kept = 0;
                for (uint32_t x = off[r]; x < off[r + 1]; x++) kept += tgt[x] >= 0;
                minOff[c + 1] = kept;
            }
        });
        for (size_t c = 0; c < classes; c++) minOff[c + 1] += minOff[c];
        refit(minSym, minOff[classes]);
        refit(minTgt, minOff[classes]);
        workers.forRange(classes, MINIMIZE_CHUNK, [&](size_t b, size_t end) {
            for (size_t c = b; c < end; c++) {
                int32_t r = rep[c];
                uint32_t at = minOff[c];
                for (uint32_t x = off[r]; x < off[r + 1]; x++) {
                    if (tgt[x] < 0) continue;
                    minSym[at] = sym[x];
                    minTgt[at++] = tgt[x];
                }
            }
        });
        writer.start([&out, &minLayer, d] { out.put(d, minLayer); });
        if (!fits(layerBytes(n, e))) {
            writer.wait();
            minLayer = Layer();
        }
        clsNext.swap(cls);
        workers.progress("minimize", L - d, L);
    }
    writer.wait();
    reader.wait();
    fclose(sink.f);
    std::remove(raw.c_str());
    if (clsNext.empty() || clsNext[0] < 0) {
        out.reset();
        return LayeredDfa::emptyLanguage(name);
    }
    out.start = clsNext[0];
    return out;
}

// Words of length W, one pass over the layers.
double countWords(const LayeredDfa& d, int W) {
    Layer layer;
    d.get(0, layer);
    if (layer.size() == 0) return 0;
    std::vector<double> ways(layer.size(), 0), next;
    ways[d.start] = 1;
    for (int len = 0; len < W; len++) {
        next.assign(d.statesAt(len + 1), 0);
        for (size_t v = 0; v < layer.size(); v++)
            if (ways[v] != 0)
                for (uint32_t e = layer.off[v]; e < layer.off[v + 1]; e++) next[layer.tgt[e]] += ways[v];
        ways.swap(next);
        d.get(len + 1, layer);
        if (layer.size() == 0) return 0;
    }
    double total = 0;
    for (size_t v = 0; v < layer.size(); v++) if (layer.acc[v]) total += ways[v];
    return total;
}

bool acceptsFlat(const LayeredDfa& d, int W) {
    Layer layer;
    int32_t q = d.start;
    for (int i = 0; i < W; i++) {
        d.get(i, layer);
        if ((size_t)q >= layer.size()) return false;
        int32_t next = -1;
        for (uint32_t e = layer.off[q]; e < layer.off[q + 1]; e++) if (layer.sym[e] == 0) next = layer.tgt[e];
        if (next < 0) return false;
        q = next;
    }
    d.get(W, layer);
    return (size_t)q < layer.size() && layer.acc[q];
}

// The canonical encoding (BFS renumbering; edges are stored in increasing symbol order), one layer at a time.
// A BFS from the start meets the layers in order, so a state's number is the count of states in the layers
// before its own plus its rank of discovery in its layer.
class CanonicalWalker {
public:
    explicit CanonicalWalker(const LayeredDfa& d) : d(d) {
        d.get(0, layer);
        if (layer.size() > 0) order.push_back(d.start);
    }
    // the next layer's encoding; false once every layer is done
    bool next(std::vector<uint64_t>& out) {
        out.clear();
        if (order.empty()) return false;
        const uint64_t nextBase = base + order.size();
        num.assign(d.statesAt(depth + 1), -1);
        nextOrder.clear();
        for (int32_t v : order) {
            out.push_back(layer.acc[v] ? 0xAULL : 0xBULL);
            for (uint32_t e = layer.off[v]; e < layer.off[v + 1]; e++) {
                int32_t t = layer.tgt[e];
                if (num[t] < 0) {
                    num[t] = (int32_t)nextOrder.size();
                    nextOrder.push_back(t);
                }
                out.push_back((uint64_t)layer.sym[e] << 40 | (nextBase + (uint64_t)num[t]));
            }
            out.push_back(0xFFFFULL);
        }
        order.swap(nextOrder);
        base = nextBase;
        d.get(++depth, layer);
        return true;
    }

private:
    const LayeredDfa& d;
    Layer layer;
    std::vector<int32_t> order, nextOrder, num;
    uint64_t base = 0;
    size_t depth = 0;
};

// What the main loop needs of a row: its word count, whether it accepts the flat frontier, and the hash of
// its canonical encoding (the same values as countWords, acceptsFlat and CanonicalWalker give).
struct RowSummary {
    double words = 0;
    bool flat = false;
    std::pair<uint64_t, uint64_t> hash;
};

// One pass over the row's layers for all three, so a row is read from disk once instead of three times. The hash is
// a chain over the canonical order and cannot be split, but reading the next layer and counting the words can
// happen meanwhile on two more threads.
RowSummary summarize(const LayeredDfa& d, int W) {
    RowSummary s;
    uint64_t h1 = 0x243F6A8885A308D3ULL, h2 = 0x13198A2E03707344ULL;
    auto mix = [&](uint64_t v) {
        h1 ^= v + 0x9E3779B97F4A7C15ULL + (h1 << 6) + (h1 >> 2);
        h1 *= 0xBF58476D1CE4E5B9ULL;
        h2 += v * 0x94D049BB133111EBULL;
        h2 ^= h2 >> 31;
        h2 *= 0xD6E8FEB86659FD93ULL;
    };
    Layer layer, following;
    d.get(0, layer);
    RawVector<int32_t> order, nextOrder, num;
    RawVector<double> ways, next;
    int32_t flat = -1;  // the state the all-zero prefix leads to, or -1
    if (layer.size() > 0) {
        order.push_back(d.start);
        ways.assign(layer.size(), 0);
        ways[d.start] = 1;
        flat = d.start;
    }
    // the words of each length that lead to each state of the next layer
    auto count = [&](int len) {
        if (len == W) {
            for (size_t v = 0; v < layer.size(); v++) if (layer.acc[v]) s.words += ways[v];
            s.flat = flat >= 0 && layer.acc[flat];
            return;
        }
        next.assign(d.statesAt(len + 1), 0);
        for (size_t v = 0; v < layer.size(); v++)
            if (ways[v] != 0)
                for (uint32_t e = layer.off[v]; e < layer.off[v + 1]; e++) next[layer.tgt[e]] += ways[v];
        ways.swap(next);
        if (flat >= 0) {
            int32_t to = -1;
            for (uint32_t e = layer.off[flat]; e < layer.off[flat + 1]; e++) if (layer.sym[e] == 0) to = layer.tgt[e];
            flat = to;
        }
    };
    uint64_t base = 0;
    for (int len = 0; !order.empty(); len++) {
        auto readNext = [&] { d.get(len + 1, following); };
        const bool threaded = layer.size() >= SUMMARY_THREAD_STATES;
        std::thread reader, counter;
        if (threaded) {
            reader = std::thread(readNext);
            counter = std::thread([&] { count(len); });
        }
        // the canonical encoding of this layer (as in CanonicalWalker::next); its states are visited in no useful
        // order, so each one's records are fetched a few states ahead
        const uint64_t nextBase = base + order.size();
        num.assign(d.statesAt(len + 1), -1);
        nextOrder.clear();
        const size_t n = order.size();
        for (size_t i = 0; i < n; i++) {
            if (i + 24 < n) {
                const int32_t ahead = order[i + 24];
                __builtin_prefetch(&layer.off[ahead]);
                __builtin_prefetch(&layer.acc[ahead]);
            }
            if (i + 16 < n) {
                const uint32_t e = layer.off[order[i + 16]];
                __builtin_prefetch(layer.tgt.data() + e);
                __builtin_prefetch(layer.sym.data() + e);
            }
            if (i + 8 < n) {
                const int32_t ahead = order[i + 8];
                for (uint32_t e = layer.off[ahead]; e < layer.off[ahead + 1]; e++)
                    __builtin_prefetch(&num[layer.tgt[e]], 1);
            }
            const int32_t v = order[i];
            mix(layer.acc[v] ? 0xAULL : 0xBULL);
            for (uint32_t e = layer.off[v]; e < layer.off[v + 1]; e++) {
                int32_t t = layer.tgt[e];
                if (num[t] < 0) {
                    num[t] = (int32_t)nextOrder.size();
                    nextOrder.push_back(t);
                }
                mix((uint64_t)layer.sym[e] << 40 | (nextBase + (uint64_t)num[t]));
            }
            mix(0xFFFFULL);
        }
        if (threaded) {
            counter.join();
            reader.join();
        } else {
            count(len);
            readNext();
        }
        order.swap(nextOrder);
        base = nextBase;
        std::swap(layer, following);
    }
    s.hash = {h1, h2};
    return s;
}

std::vector<uint64_t> canonicalForm(const LayeredDfa& d) {
    std::vector<uint64_t> enc, part;
    CanonicalWalker walk(d);
    while (walk.next(part)) enc.insert(enc.end(), part.begin(), part.end());
    return enc;
}

// Whether two minimal DFAs accept the same words: their canonical encodings compared layer by layer.
bool sameLanguage(const LayeredDfa& a, const LayeredDfa& b) {
    if (a.size() != b.size() || a.edges() != b.edges()) return false;
    CanonicalWalker wa(a), wb(b);
    std::vector<uint64_t> pa, pb;
    while (true) {
        bool ra = wa.next(pa), rb = wb.next(pb);
        if (ra != rb) return false;
        if (!ra) return true;
        if (pa != pb) return false;
    }
}

// --lookahead k: drop frontiers containing a window of WINDOW_COLS columns whose cells of the next k rows
// cannot be covered even with every cell around the window empty (the most room pieces can get), with the
// real wall where the window touches one. Such a frontier has no k-row continuation, so the kept set's
// descendants are exactly the full set's: repeats and rectangles are found as before, and an empty kept
// set means the width dies within k rows (the exact death row is then found by stepping the full set).
// On small widths 7-column windows catch 99-100% of the frontiers that die within 1-3 rows.
constexpr int WINDOW_COLS = 7;
constexpr int WINDOW_MARGIN = 6;  // a piece reaches at most 6 columns from any of its cells

class Lookahead {
public:
    Lookahead(const std::vector<Orientation>& oris, int rows) : rows(rows) {
        for (auto& o : oris) {
            std::vector<Cell> shape;
            for (auto& c : o.cells) shape.push_back(c);
            shapes.push_back(shape);
        }
    }

    int depth() const { return rows; }

    // the frontiers of d with no bad window (d is a layered DFA of width-W words)
    // The product of d with the last w-1 columns read is built one column position at a time (each position's
    // states in parallel) and written to the scratch file, then minimized last layer first, so only one layer
    // of it is ever in memory.
    LayeredDfa keep(LayeredDfa d, int W, ScratchFiles& files, Workers& workers) const {
        if (rows == 0) return d;
        if (W > WINDOW_COLS && filterCovers(d, workers)) return keepFiltered(d, W, files, workers);
        const int w = std::min(WINDOW_COLS, W);
        const uint64_t mask = w > 1 ? (1ULL << (6 * (w - 1))) - 1 : 0;
        DiskSink sink;
        const std::string raw = files.fresh();
        sink.f = fopen(raw.c_str(), "w+b");
        if (!sink.f) fail("cannot open scratch file " + raw);
        Layer in;
        Segmented<WindowKey> layer(std::vector<WindowKey>{{d.start, 0}});
        std::vector<std::unordered_map<uint64_t, bool>> caches(workers.size());  // in front of the shared memo
        for (int pos = 0; pos <= W && !layer.empty(); pos++) {
            d.get(pos, in);
            workers.progress("prune", pos, W);
            size_t parts = (layer.size() + KEEP_CHUNK - 1) / KEEP_CHUNK;
            std::vector<LayerOutput> out(parts);
            auto nextKeys = std::make_unique<ShardedIds<WindowKey, WindowKeyHash>>();
            workers.forRange(parts, 1, [&](size_t b, size_t e, int worker) {
                auto& cache = caches[worker];
                for (size_t p = b; p < e; p++) {
                    LayerOutput& o = out[p];
                    for (size_t i = p * KEEP_CHUNK; i < std::min(layer.size(), (p + 1) * KEEP_CHUNK); i++) {
                        const WindowKey& key = layer[i];
                        uint8_t degree = 0;
                        for (uint32_t x = in.off[key.v]; x < in.off[key.v + 1]; x++) {
                            uint64_t window = key.hist << 6 | in.sym[x];
                            // the window of columns pos-w+1..pos, complete once w columns are read
                            if (pos + 1 >= w && bad(window, w, pos + 1 == w, pos + 1 == W, cache)) continue;
                            o.sym.push_back(in.sym[x]);
                            o.tgt.push_back(nextKeys->intern(WindowKey{in.tgt[x], window & mask}));
                            degree++;
                        }
                        o.acc.push_back(in.acc[key.v]);
                        o.degree.push_back(degree);
                    }
                }
            });
            peakLayer = std::max(peakLayer, layer.size());
            layer = nextKeys->finish();
            nextKeys.reset();
            writeLayer(out, layer.offsets, sink, workers);
        }
        return minimizeFromDisk(sink, raw, files.fresh(), workers);
    }

    // keep() through the window filter: the product's second component is the filter's state
    LayeredDfa keepFiltered(const LayeredDfa& d, int W, ScratchFiles& files, Workers& workers) const {
        const Filter& f = *filter;
        DiskSink sink;
        const std::string raw = files.fresh();
        sink.f = fopen(raw.c_str(), "w+b");
        if (!sink.f) fail("cannot open scratch file " + raw);
        Layer in;
        Segmented<WindowKey> layer(std::vector<WindowKey>{{d.start, (uint64_t)f.start}});
        for (int pos = 0; pos <= W && !layer.empty(); pos++) {
            d.get(pos, in);
            workers.progress("prune", pos, W);
            size_t parts = (layer.size() + KEEP_CHUNK - 1) / KEEP_CHUNK;
            std::vector<LayerOutput> out(parts);
            auto nextKeys = std::make_unique<ShardedIds<WindowKey, WindowKeyHash>>();
            workers.forRange(parts, 1, [&](size_t b, size_t e) {
                for (size_t p = b; p < e; p++) {
                    LayerOutput& o = out[p];
                    for (size_t i = p * KEEP_CHUNK; i < std::min(layer.size(), (p + 1) * KEEP_CHUNK); i++) {
                        const WindowKey& key = layer[i];
                        const size_t row = (size_t)key.hist * f.m;
                        uint8_t degree = 0;
                        for (uint32_t x = in.off[key.v]; x < in.off[key.v + 1]; x++) {
                            int32_t next = f.next[row + f.index[in.sym[x]]];
                            if (next == f.dead) continue;
                            o.sym.push_back(in.sym[x]);
                            o.tgt.push_back(nextKeys->intern(WindowKey{in.tgt[x], (uint64_t)next}));
                            degree++;
                        }
                        o.acc.push_back(in.acc[key.v] && f.acc[key.hist]);
                        o.degree.push_back(degree);
                    }
                }
            });
            peakLayer = std::max(peakLayer, layer.size());
            layer = nextKeys->finish();
            nextKeys.reset();
            writeLayer(out, layer.offsets, sink, workers);
        }
        return minimizeFromDisk(sink, raw, files.fresh(), workers);
    }

    size_t peak() const { return peakLayer; }  // the largest layer of a window product

    // the filter for building d's next row already pruned, or null (no lookahead, a narrow width, or too many
    // symbols)
    const WindowFilter* onlineFilter(const LayeredDfa& d, int W, Workers& workers) const {
        if (rows == 0 || W <= WINDOW_COLS || !filterCovers(d, workers)) return nullptr;
        return filter.get();
    }

private:
    static constexpr size_t MAX_FILTER_ALPHABET = 12;  // 12^7 windows, three tests each
    static constexpr size_t FILTER_CHUNK = 1 << 14;
    using Filter = WindowFilter;
    mutable std::unique_ptr<Filter> filter;

    // Whether a filter covering d's symbols exists, building (or widening) it when that alphabet is small
    // enough. The kept sets are the same either way; the filter only makes keep() faster and smaller.
    bool filterCovers(const LayeredDfa& d, Workers& workers) const {
        std::array<char, 64> used{};
        for (int s = 0; s < 64; s++) used[s] = (char)(d.symbolsUsed() >> s & 1);
        if (filter) {
            bool covered = true;
            for (int s = 0; s < 64; s++) if (used[s] && filter->index[s] < 0) covered = false;
            if (covered) return true;
            for (int s = 0; s < 64; s++) if (filter->index[s] >= 0) used[s] = 1;
        }
        std::vector<int> alphabet;
        for (int s = 0; s < 64; s++) if (used[s]) alphabet.push_back(s);
        if (alphabet.size() > MAX_FILTER_ALPHABET) return false;
        auto t = std::chrono::steady_clock::now();
        buildFilter(alphabet, workers);
        std::cerr << "    window filter over " << alphabet.size() << " symbols: " << filter->states << " states ("
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() << " s)\n"
                  << std::flush;
        return true;
    }

    // The minimal DFA of the words (over `alphabet`) that keep() keeps for widths > WINDOW_COLS: the first
    // complete window is tested with the left wall, later ones without walls, and the last one with the right
    // wall instead (a state accepts when its last window passes that test). Every window over the alphabet
    // is tested once, in parallel; the DFA's states are the prefixes shorter than a window and the last
    // WINDOW_COLS-1 symbols with the result of the right-wall test, minimized by Moore refinement.
    void buildFilter(const std::vector<int>& alphabet, Workers& workers) const {
        const int m = (int)alphabet.size(), w = WINDOW_COLS;
        uint64_t windows = 1;
        for (int i = 0; i < w; i++) windows *= m;
        const uint64_t histories = windows / m;
        constexpr uint8_t BAD_NONE = 1, BAD_LEFT = 2, BAD_RIGHT = 4;
        std::vector<uint8_t> verdict(windows, 0);
        workers.forRange(windows, FILTER_CHUNK, [&](size_t b, size_t e) {
            for (uint64_t i = b; i < e; i++) {
                uint64_t window = 0, rest = i;
                std::array<int, WINDOW_COLS> digit{};
                for (int c = w - 1; c >= 0; c--) { digit[c] = (int)(rest % m); rest /= m; }
                for (int c = 0; c < w; c++) window = window << 6 | (uint64_t)alphabet[digit[c]];
                uint8_t v = 0;
                if (badUncached(window, w, false, false)) v |= BAD_NONE;
                if (badUncached(window, w, true, false)) v |= BAD_LEFT;
                verdict[i] = v;
            }
        });
        // the orientations are closed under mirroring (orientationsOf), so a window fails at the right wall
        // exactly when its mirror image fails at the left wall
        std::vector<uint8_t> badRight(windows, 0);
        workers.forRange(windows, FILTER_CHUNK, [&](size_t b, size_t e) {
            for (uint64_t i = b; i < e; i++) {
                uint64_t mirror = 0, rest = i;
                for (int c = 0; c < w; c++) { mirror = mirror * m + rest % m; rest /= m; }
                badRight[i] = verdict[mirror] & BAD_LEFT;
            }
        });
        for (uint64_t i = 0; i < windows; i++) if (badRight[i]) verdict[i] |= BAD_RIGHT;
        std::vector<uint8_t>().swap(badRight);
        // raw states: prefixes of length 0..w-1, then (history, accepts) pairs, END, DEAD
        std::vector<uint64_t> prefixBase(w);
        uint64_t n = 0;
        for (uint64_t len = 0, size = 1; len < (uint64_t)w; len++, size *= m) { prefixBase[len] = n; n += size; }
        const uint64_t steadyBase = n;
        n += 2 * histories;
        const uint64_t END = n++, DEAD = n++;
        if (n * m >= INT32_MAX) fail("the window filter's alphabet is too large");
        std::vector<int32_t> raw(n * m, (int32_t)DEAD);
        std::vector<uint8_t> rawAcc(n, 0);
        rawAcc[END] = 1;
        for (uint64_t len = 0, size = 1; len + 1 < (uint64_t)w; len++, size *= m)
            for (uint64_t v = 0; v < size; v++)
                for (int a = 0; a < m; a++) raw[(prefixBase[len] + v) * m + a] = (int32_t)(prefixBase[len + 1] + v * m + a);
        for (uint64_t v = 0; v < histories; v++)
            for (int a = 0; a < m; a++) {
                uint64_t win = v * m + a;
                if (!(verdict[win] & BAD_LEFT)) raw[(prefixBase[w - 1] + v) * m + a] = (int32_t)(steadyBase + 2 * (win % histories));
            }
        for (uint64_t h = 0; h < histories; h++)
            for (int acc = 0; acc < 2; acc++) {
                uint64_t s = steadyBase + 2 * h + acc;
                rawAcc[s] = (uint8_t)acc;
                for (int a = 0; a < m; a++) {
                    uint64_t win = h * m + a;
                    bool goodNone = !(verdict[win] & BAD_NONE), goodRight = !(verdict[win] & BAD_RIGHT);
                    uint64_t t = DEAD;
                    if (goodNone) t = steadyBase + 2 * (win % histories) + (goodRight ? 1 : 0);
                    else if (goodRight) t = END;
                    raw[s * m + a] = (int32_t)t;
                }
            }
        std::vector<uint8_t>().swap(verdict);
        // Moore refinement
        std::vector<int32_t> cls(n);
        for (uint64_t s = 0; s < n; s++) cls[s] = rawAcc[s];
        const size_t classes = refineClasses(cls, m, [&](size_t s, int a) { return raw[s * m + a]; });
        auto f = std::make_unique<Filter>();
        f->index.fill(-1);
        for (int a = 0; a < m; a++) f->index[alphabet[a]] = (int8_t)a;
        f->m = m;
        f->next.assign(classes * m, -1);
        f->acc.assign(classes, 0);
        for (uint64_t s = 0; s < n; s++) {
            f->acc[cls[s]] = rawAcc[s];
            for (int a = 0; a < m; a++) f->next[(size_t)cls[s] * m + a] = cls[raw[s * m + a]];
        }
        f->start = cls[prefixBase[0]];
        f->dead = cls[DEAD];
        f->states = classes;
        filter = std::move(f);
    }

    static constexpr size_t KEEP_CHUNK = 1 << 12;
    static constexpr int MEMO_SHARDS = 64;
    struct WindowKey {
        int32_t v;
        uint64_t hist;
        bool operator==(const WindowKey& o) const { return v == o.v && hist == o.hist; }
    };
    struct WindowKeyHash {
        size_t operator()(const WindowKey& k) const {
            uint64_t h = (uint64_t)(uint32_t)k.v * 0x9E3779B97F4A7C15ULL ^ k.hist * 0xBF58476D1CE4E5B9ULL;
            h ^= h >> 31;
            h *= 0x94D049BB133111EBULL;
            return h ^ (h >> 29);
        }
    };
    struct MemoShard {
        std::mutex m;
        std::unordered_map<uint64_t, bool> verdicts;
    };
    int rows;
    std::vector<std::vector<Cell>> shapes;  // (dr, dc) from the first row-major cell
    mutable std::array<MemoShard, MEMO_SHARDS> memo;
    mutable size_t peakLayer = 0;

    // window: w columns of 6 bits, oldest in the highest bits
    bool bad(uint64_t window, int w, bool leftWall, bool rightWall, std::unordered_map<uint64_t, bool>& cache) const {
        uint64_t key = window << 3 | (uint64_t)leftWall << 1 | (uint64_t)rightWall;
        if (auto it = cache.find(key); it != cache.end()) return it->second;
        MemoShard& shard = memo[(key * 0x9E3779B97F4A7C15ULL) >> 58];
        {
            std::lock_guard<std::mutex> lock(shard.m);
            auto it = shard.verdicts.find(key);
            if (it != shard.verdicts.end()) return cache.emplace(key, it->second).first->second;
        }
        bool result = badUncached(window, w, leftWall, rightWall);
        cache.emplace(key, result);
        std::lock_guard<std::mutex> lock(shard.m);
        shard.verdicts.emplace(key, result);
        return result;
    }

    bool badUncached(uint64_t window, int w, bool leftWall, bool rightWall) const {
        FillArea area;
        area.left = leftWall ? 0 : WINDOW_MARGIN;
        area.w = w;
        area.width = area.left + w + (rightWall ? 0 : WINDOW_MARGIN);
        area.height = 6 + rows;  // cells above the k rows can hold the pieces that cover them
        for (int c = 0; c < w; c++) area.cols[area.left + c] = (window >> (6 * (w - 1 - c))) & 63;
        return !fill(area, 0);
    }

    struct FillArea {
        std::array<uint32_t, WINDOW_COLS + 2 * WINDOW_MARGIN> cols{};
        int left = 0, w = 0, width = 0, height = 0;
    };

    // whether the first `rows` rows of the window's columns can be covered; rows below `fromRow` are full
    bool fill(FillArea& a, int fromRow) const {
        int r0 = -1, c0 = -1;
        for (int r = fromRow; r < rows && r0 < 0; r++)
            for (int c = a.left; c < a.left + a.w; c++)
                if (!(a.cols[c] >> r & 1)) { r0 = r; c0 = c; break; }
        if (r0 < 0) return true;
        for (auto& shape : shapes) {
            for (auto& anchor : shape) {
                bool ok = true;
                for (auto& cell : shape) {
                    int r = r0 + cell.first - anchor.first, c = c0 + cell.second - anchor.second;
                    if (r < 0 || r >= a.height || c < 0 || c >= a.width || (a.cols[c] >> r & 1)) { ok = false; break; }
                }
                if (!ok) continue;
                for (auto& cell : shape) a.cols[c0 + cell.second - anchor.second] |= 1u << (r0 + cell.first - anchor.first);
                bool done = fill(a, r0);
                for (auto& cell : shape) a.cols[c0 + cell.second - anchor.second] &= ~(1u << (r0 + cell.first - anchor.first));
                if (done) return true;
            }
        }
        return false;
    }
};

struct SeenRow { int32_t row; uint64_t h1, h2; };

// Everything needed to continue a run: row `row`'s language, the hashes and state counts of the rows before.
struct Checkpoint {
    int32_t width = 0, startRow = 0, row = 0;
    double seconds = 0;
    std::string pieceKey;
    std::vector<SeenRow> seen;
    std::vector<uint64_t> counts;
    LayeredDfa lang;
};

// n, e (uint64), start (int32), acc[n], degree[n] (uint8), sym[e], tgt[e] (int32); edges in state order, the
// states numbered layer by layer. Written from one pass over the layers, each layer's four parts in place.
void writeLanguage(FILE* f, const LayeredDfa& d) {
    const uint64_t n = d.size(), e = d.edges();
    if (n >= INT32_MAX) fail("the automaton is too large for 32-bit ids");
    writeValue(f, n, "language");
    writeValue(f, e, "language");
    writeValue(f, d.start, "language");
    const int64_t accAt = FTELL(f), degreeAt = accAt + (int64_t)n, symAt = degreeAt + (int64_t)n,
                  tgtAt = symAt + (int64_t)e;
    Layer l;
    std::vector<uint8_t> degree;
    std::vector<int32_t> global;
    uint64_t base = 0, edgeBase = 0;
    auto at = [&](int64_t pos) { if (FSEEK(f, pos, SEEK_SET) != 0) fail("seek failed while writing an automaton"); };
    for (size_t k = 0; k < d.depth(); k++) {
        d.get(k, l);
        const uint64_t nextBase = base + l.size();
        degree.resize(l.size());
        for (size_t v = 0; v < l.size(); v++) degree[v] = (uint8_t)(l.off[v + 1] - l.off[v]);  // at most SYMBOLS
        global.resize(l.tgt.size());
        for (size_t x = 0; x < l.tgt.size(); x++) global[x] = (int32_t)(nextBase + (uint64_t)l.tgt[x]);
        at(accAt + (int64_t)base);
        writeAll(f, l.acc.data(), l.size(), "language");
        at(degreeAt + (int64_t)base);
        writeAll(f, degree.data(), l.size(), "language");
        at(symAt + (int64_t)edgeBase);
        writeAll(f, l.sym.data(), l.sym.size(), "language");
        at(tgtAt + 4 * (int64_t)edgeBase);
        writeAll(f, global.data(), 4 * global.size(), "language");
        base = nextBase;
        edgeBase += l.sym.size();
    }
    at(tgtAt + 4 * (int64_t)e);
}

// depth (uint64), then per layer: n, e (uint64), acc[n], degree[n] (uint8), sym[e], tgt[e] (int32, local ids in
// the next layer). Unlike writeLanguage() no id spans the whole automaton, so its size is not limited to 2^31.
void writeLayers(FILE* f, const LayeredDfa& d) {
    writeValue(f, (uint64_t)d.depth(), "checkpoint");
    Layer l;
    std::vector<uint8_t> degree;
    for (size_t k = 0; k < d.depth(); k++) {
        d.get(k, l);
        writeValue(f, (uint64_t)l.size(), "checkpoint");
        writeValue(f, (uint64_t)l.sym.size(), "checkpoint");
        degree.resize(l.size());
        for (size_t v = 0; v < l.size(); v++) degree[v] = (uint8_t)(l.off[v + 1] - l.off[v]);  // at most SYMBOLS
        writeAll(f, l.acc.data(), l.size(), "checkpoint");
        writeAll(f, degree.data(), l.size(), "checkpoint");
        writeAll(f, l.sym.data(), l.sym.size(), "checkpoint");
        writeAll(f, l.tgt.data(), 4 * l.tgt.size(), "checkpoint");
    }
}

void readLayers(FILE* f, LayeredDfa& d, const std::string& path) {
    const uint64_t depth = readValue<uint64_t>(f, "checkpoint");
    if (depth == 0) fail(path + " is damaged (no layers)");
    Layer l;
    std::vector<uint8_t> degree;
    uint64_t targets = 1;  // layer 0 is the start state alone
    for (size_t k = 0; k < depth; k++) {
        const uint64_t count = readValue<uint64_t>(f, "checkpoint"), edges = readValue<uint64_t>(f, "checkpoint");
        if (count != targets) fail(path + " is damaged (layer size)");
        if (count >= INT32_MAX || edges > count * SYMBOLS) fail(path + " is damaged (layer counts)");
        l.acc.resize(count);
        readAll(f, l.acc.data(), count, "checkpoint");
        degree.resize(count);
        readAll(f, degree.data(), count, "checkpoint");
        l.off.assign(count + 1, 0);
        for (uint64_t v = 0; v < count; v++) l.off[v + 1] = l.off[v] + degree[v];
        if (l.off[count] != edges) fail(path + " is damaged (edge count)");
        l.sym.resize(edges);
        l.tgt.resize(edges);
        readAll(f, l.sym.data(), edges, "checkpoint");
        readAll(f, l.tgt.data(), 4 * edges, "checkpoint");
        targets = 0;
        for (int32_t t : l.tgt) {
            if (t < 0) fail(path + " is damaged (edge target)");
            targets = std::max(targets, (uint64_t)t + 1);
        }
        d.put(k, l);
    }
    if (targets != 0) fail(path + " is damaged (edges past the last layer)");
}

// --dump: one file per row, for looking at the automata (research/automaton_view.py reads them)
void dumpLanguage(const LayeredDfa& d, const std::string& dir, int row) {
    std::string path = dir + "/row" + std::to_string(row) + ".dfa";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) fail("cannot write " + path);
    writeLanguage(f, d);
    if (fclose(f) != 0) fail("cannot finish " + path + "; is the disk full?");
}

void saveCheckpoint(const Checkpoint& c, const std::string& path) {
    std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) fail("cannot write checkpoint " + tmp);
    writeAll(f, CHECKPOINT_MAGIC, sizeof CHECKPOINT_MAGIC, "checkpoint");
    writeValue(f, c.width, "checkpoint");
    writeValue(f, c.startRow, "checkpoint");
    writeValue(f, c.row, "checkpoint");
    writeValue(f, c.seconds, "checkpoint");
    writeValue(f, (uint32_t)c.pieceKey.size(), "checkpoint");
    writeAll(f, c.pieceKey.data(), c.pieceKey.size(), "checkpoint");
    writeValue(f, (uint64_t)c.seen.size(), "checkpoint");
    for (auto& s : c.seen) { writeValue(f, s.row, "checkpoint"); writeValue(f, s.h1, "checkpoint"); writeValue(f, s.h2, "checkpoint"); }
    writeValue(f, (uint64_t)c.counts.size(), "checkpoint");
    writeAll(f, c.counts.data(), 8 * c.counts.size(), "checkpoint");
    writeLayers(f, c.lang);
    writeAll(f, CHECKPOINT_END, sizeof CHECKPOINT_END, "checkpoint");
    if (fflush(f) != 0 || fclose(f) != 0) fail("cannot finish checkpoint " + tmp + "; is the disk full?");
    std::error_code error;
    std::filesystem::rename(tmp, path, error);
    if (error) fail("cannot replace checkpoint " + path + ": " + error.message());
}

void readGlobalIds(FILE* f, LayeredDfa& d, const std::string& path);

Checkpoint loadCheckpoint(const std::string& path, ScratchFiles& files) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) fail("cannot read checkpoint " + path);
    char magic[sizeof CHECKPOINT_MAGIC];
    readAll(f, magic, sizeof magic, "checkpoint");
    const bool globalIds = memcmp(magic, CHECKPOINT_MAGIC_GLOBAL_IDS, sizeof magic) == 0;
    if (!globalIds && memcmp(magic, CHECKPOINT_MAGIC, sizeof magic) != 0) fail(path + " is not a checkpoint of this program");
    Checkpoint c;
    c.width = readValue<int32_t>(f, "checkpoint");
    c.startRow = readValue<int32_t>(f, "checkpoint");
    c.row = readValue<int32_t>(f, "checkpoint");
    c.seconds = readValue<double>(f, "checkpoint");
    c.pieceKey.resize(readValue<uint32_t>(f, "checkpoint"));
    readAll(f, c.pieceKey.data(), c.pieceKey.size(), "checkpoint");
    c.seen.resize(readValue<uint64_t>(f, "checkpoint"));
    for (auto& s : c.seen) { s.row = readValue<int32_t>(f, "checkpoint"); s.h1 = readValue<uint64_t>(f, "checkpoint"); s.h2 = readValue<uint64_t>(f, "checkpoint"); }
    c.counts.resize(readValue<uint64_t>(f, "checkpoint"));
    readAll(f, c.counts.data(), 8 * c.counts.size(), "checkpoint");
    c.lang = LayeredDfa(files.fresh());
    if (globalIds) readGlobalIds(f, c.lang, path);
    else readLayers(f, c.lang, path);
    char end[sizeof CHECKPOINT_END];
    readAll(f, end, sizeof end, "checkpoint");
    if (memcmp(end, CHECKPOINT_END, sizeof end) != 0) fail(path + " is damaged (no end mark)");
    fclose(f);
    c.lang.start = 0;
    return c;
}

// The old format, writeLanguage()'s layout with ids over the whole automaton, read one layer at a time: its states
// are numbered layer by layer (layer 0 is the start state), so each layer is the range of its predecessor's targets.
void readGlobalIds(FILE* f, LayeredDfa& d, const std::string& path) {
    const uint64_t n = readValue<uint64_t>(f, "checkpoint"), e = readValue<uint64_t>(f, "checkpoint");
    const int32_t start = readValue<int32_t>(f, "checkpoint");
    if (n == 0 || start != 0) fail(path + " is damaged (start state)");
    const int64_t accAt = FTELL(f), degreeAt = accAt + (int64_t)n, symAt = degreeAt + (int64_t)n,
                  tgtAt = symAt + (int64_t)e, endAt = tgtAt + 4 * (int64_t)e;
    auto at = [&](int64_t pos) { if (FSEEK(f, pos, SEEK_SET) != 0) fail(path + " is damaged (too short)"); };
    Layer l;
    std::vector<uint8_t> degree;
    uint64_t lo = 0, hi = 1, edgeLo = 0;
    for (size_t k = 0; lo < hi; k++) {
        const uint64_t count = hi - lo;
        degree.resize(count);
        at(degreeAt + (int64_t)lo);
        readAll(f, degree.data(), count, "checkpoint");
        l.off.assign(count + 1, 0);
        for (uint64_t v = 0; v < count; v++) l.off[v + 1] = l.off[v] + degree[v];
        const uint64_t layerEdges = l.off[count];
        if (edgeLo + layerEdges > e) fail(path + " is damaged (edge count)");
        l.acc.resize(count);
        at(accAt + (int64_t)lo);
        readAll(f, l.acc.data(), count, "checkpoint");
        l.sym.resize(layerEdges);
        l.tgt.resize(layerEdges);
        at(symAt + (int64_t)edgeLo);
        readAll(f, l.sym.data(), layerEdges, "checkpoint");
        at(tgtAt + 4 * (int64_t)edgeLo);
        readAll(f, l.tgt.data(), 4 * layerEdges, "checkpoint");
        uint64_t nextHi = hi;
        for (int32_t& t : l.tgt) {
            if (t < 0 || (uint64_t)t < hi || (uint64_t)t >= n) fail(path + " is damaged (edge target)");
            nextHi = std::max(nextHi, (uint64_t)t + 1);
            t -= (int32_t)hi;
        }
        d.put(k, l);
        edgeLo += layerEdges;
        lo = hi;
        hi = nextHi;
    }
    if (lo != n || edgeLo != e) fail(path + " is damaged (states outside the layers)");
    at(endAt);
}

struct Options {
    int width = 0;
    int startRow = DEFAULT_START_ROW;
    std::vector<Cell> cells;
    std::string cellsText, checkpoint, scratch, dumpDir;
    int lookahead = 0;
    int threads = 1;
    size_t smallRows = SMALL_ROW_STATES;
    bool progress = false;
    int parentPid = 0;  // > 0: exit when this process is gone (the app was closed or crashed)
};

const char* USAGE =
    "usage: exact_width --width W --cells \"x,y x,y ...\" --scratch FILE [--checkpoint FILE] [--start-row R]\n"
    "                   [--dump DIR] [--lookahead K] [--threads N] [--small-rows N] [--progress]\n"
    "                   [--parent-pid PID] [--memory-mb MB]\n"
    "Decides exactly whether the piece's width-W half-strip dies, tiles a rectangle or fills forever.\n"
    "With --checkpoint, resumes from FILE if it exists and rewrites it after every row. The scratch file\n"
    "holds one raw row. --dump writes every row's minimal automaton to DIR/row<r>.dfa. --lookahead K keeps only\n"
    "frontiers that can fill K more rows (same verdicts; the state counts are of the kept sets). --threads N\n"
    "spreads each row's work over N threads (same verdicts and state counts). --progress prints\n"
    "'progress PHASE DONE TOTAL' lines (PHASE build, minimize or prune; columns of the row) at most once a second.\n"
    "--memory-mb keeps more in memory, as long as the process stays below MB (faster, same results); without it as\n"
    "much as possible waits on disk. "
    "Rows of at most --small-rows states (default 32768) are kept, so a later row equal to one is confirmed at\n"
    "once; a row whose hash matches a larger earlier row is confirmed by stepping one more period and comparing\n"
    "the two later rows exactly.\n";

int parseInt(const std::string& text, const char* what) {
    try {
        size_t used = 0;
        int v = std::stoi(text, &used);
        if (used != text.size()) throw std::invalid_argument(text);
        return v;
    } catch (const std::exception&) {
        fail(std::string(what) + " must be a whole number, got '" + text + "'");
    }
}

std::vector<Cell> parseCells(const std::string& text) {
    std::vector<Cell> cells;
    std::istringstream in(text);
    std::string item;
    while (in >> item) {
        size_t comma = item.find(',');
        if (comma == std::string::npos) fail("cells look like \"0,0 1,0 2,0\", got '" + item + "'");
        int x = parseInt(item.substr(0, comma), "a cell x"), y = parseInt(item.substr(comma + 1), "a cell y");
        cells.push_back({y, x});
    }
    if (cells.empty()) fail("--cells is empty");
    if (std::set<Cell>(cells.begin(), cells.end()).size() != cells.size()) fail("--cells repeats a cell");
    return cells;
}

Options parseOptions(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") { std::cout << USAGE; std::exit(0); }
        if (a == "--progress") { o.progress = true; continue; }
        if (i + 1 >= argc) fail("missing value after " + a + "\n" + USAGE);
        std::string v = argv[++i];
        if (a == "--width") o.width = parseInt(v, "--width");
        else if (a == "--start-row") o.startRow = parseInt(v, "--start-row");
        else if (a == "--cells") { o.cellsText = v; o.cells = parseCells(v); }
        else if (a == "--checkpoint") o.checkpoint = v;
        else if (a == "--scratch") o.scratch = v;
        else if (a == "--dump") o.dumpDir = v;
        else if (a == "--lookahead") o.lookahead = parseInt(v, "--lookahead");
        else if (a == "--threads") o.threads = parseInt(v, "--threads");
        else if (a == "--memory-mb") {
            const int n = parseInt(v, "--memory-mb");
            if (n < 0) fail("--memory-mb must be 0 or more");
            memoryBudget = (uint64_t)n << 20;
        }
        else if (a == "--parent-pid") o.parentPid = parseInt(v, "--parent-pid");
        else if (a == "--small-rows") {
            const int n = parseInt(v, "--small-rows");
            if (n < 0) fail("--small-rows must be 0 or more");
            o.smallRows = (size_t)n;
        }
        else fail("unknown option " + a + "\n" + USAGE);
    }
    if (o.width < 1 || o.width > 2000) fail("--width must be between 1 and 2000");
    if (o.startRow < 0 || o.startRow > 12) fail("--start-row must be between 0 and 12");
    if (o.lookahead < 0 || o.lookahead > 6) fail("--lookahead must be between 0 and 6");
    if (o.threads < 1 || o.threads > MAX_THREADS) fail("--threads must be between 1 and " + std::to_string(MAX_THREADS));
    if (o.cells.empty() || o.scratch.empty()) fail(std::string("--width, --cells and --scratch are required\n") + USAGE);
    return o;
}

// A volunteer's app may be force-quit or crash; without this the exact search would keep running (and
// holding tens of GB of scratch space) after its parent is gone. The app passes its own PID.
void watchParent(int parentPid) {
    if (parentPid <= 0) return;
    std::thread([parentPid] {
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
#ifdef _WIN32
            HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)parentPid);
            if (parent == nullptr) std::_Exit(1);
            const DWORD state = WaitForSingleObject(parent, 0);
            CloseHandle(parent);
            if (state == WAIT_OBJECT_0) std::_Exit(1);
#else
            if (kill((pid_t)parentPid, 0) != 0 && errno == ESRCH) std::_Exit(1);
#endif
        }
    }).detach();
}

std::string pieceKeyOf(const std::vector<Orientation>& oris) {
    std::ostringstream key;
    for (auto& o : oris) {
        for (auto& c : o.cells) key << c.first << "," << c.second << " ";
        key << "|";
    }
    return key.str();
}

// The width-W words of the first rows, built width-independently up to startRow; stops early at a row
// whose width-W language is already empty or accepts the flat frontier. Returns that row and its language.
std::pair<int, LayeredDfa> firstRow(const std::vector<Orientation>& oris, int startRow, int W, ScratchFiles& files) {
    Dfa lang;
    std::array<int32_t, SYMBOLS> row;
    row.fill(-1);
    lang.next = {row, row};
    lang.next[0][0] = 1;
    lang.next[1][0] = 1;
    lang.accept = {0, 1};
    for (int r = 0;; r++) {
        LayeredDfa d = toLayered(minimizeAcyclic(restrictLength(lang, W)), files.fresh());
        if (r == startRow || countWords(d, W) == 0 || (r > 0 && acceptsFlat(d, W))) return {r, std::move(d)};
        lang = minimizeDense(nextLanguageDense(oris, lang));
        std::cerr << "universal row " << r + 1 << ": " << lang.size() << " states\n" << std::flush;
    }
}

void printCounts(const std::vector<uint64_t>& counts) {
    std::cout << "counts";
    for (auto c : counts) std::cout << " " << c;
    std::cout << "\n";
}

}  // namespace

// Thrown to end a run from inside a nested step; main returns its code once the stack (and with it every
// automaton file) is unwound. std::exit would leave the files open, and Windows cannot delete open files.
struct Finished { int code; };

int run(int argc, char** argv) {
    Options opt = parseOptions(argc, argv);
    watchParent(opt.parentPid);
    auto oris = orientationsOf(opt.cells);
    const int W = opt.width;
    Workers workers(opt.threads);
    if (opt.progress) workers.enableProgress();
    // the row automata live in <scratch>.<n> files, each deleted with its object (see Finished)
    ScratchFiles files(opt.scratch);
    files.removeLeftovers();
    auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&]() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };

    // Runs with different lookaheads keep different sets, so a checkpoint records its lookahead in the piece
    // key, and a resumed run goes on with the checkpoint's lookahead whatever --lookahead says.
    const std::string baseKey = pieceKeyOf(oris);
    const std::string lookaheadMark = "lookahead=";
    Checkpoint c;
    const bool keepCheckpoints = !opt.checkpoint.empty();
    const bool resuming = keepCheckpoints && std::filesystem::exists(opt.checkpoint);
    int lookahead = opt.lookahead;
    if (resuming) {
        c = loadCheckpoint(opt.checkpoint, files);
        bool samePiece = c.pieceKey.compare(0, baseKey.size(), baseKey) == 0;
        std::string rest = samePiece ? c.pieceKey.substr(baseKey.size()) : "";
        if (c.width != W || c.startRow != opt.startRow || !samePiece ||
            !(rest.empty() || rest.compare(0, lookaheadMark.size(), lookaheadMark) == 0))
            fail(opt.checkpoint + " belongs to another width or piece");
        lookahead = rest.empty() ? 0 : parseInt(rest.substr(lookaheadMark.size()), "the checkpoint's lookahead");
    }
    const Lookahead look(oris, lookahead);
    const std::string key = baseKey + (lookahead ? lookaheadMark + std::to_string(lookahead) : "");
    double before = 0;  // compute seconds of earlier runs (from the checkpoint)
    std::map<int32_t, LayeredDfa> recent;  // small kept rows of the last `lookahead` rows
    // Row `row`'s kept set is empty: the width dies, and this finds the first row with no filling at all. A
    // frontier pruned at row r has fillings up to row r + lookahead - 1 at most, so the unpruned language
    // stepped from the kept row row - lookahead (or from the first row) reaches every filling that can outlive
    // `row`. That kept row is in `recent`, or rebuilt from the start. Rows after `row` print as empty kept sets.
    auto deathAt = [&](int row) {
        int from = row - lookahead;
        LayeredDfa full;
        int at;
        if (from < c.startRow) {
            auto [r0, first] = firstRow(oris, opt.startRow, W, files);
            full = std::move(first);
            at = r0;
        } else {
            LayeredDfa e;
            if (auto it = recent.find(from); it != recent.end()) {
                e = std::move(it->second);
            } else {
                std::cerr << "    rebuilding the kept row " << from << " for the exact death row\n" << std::flush;
                auto [r0, first] = firstRow(oris, opt.startRow, W, files);
                e = look.keep(std::move(first), W, files, workers);
                for (int r = r0; r < from; r++) e = look.keep(advanceRow(oris, e, files, workers), W, files, workers);
            }
            full = advanceRow(oris, e, files, workers);
            at = from + 1;
        }
        while (countWords(full, W) > 0) {
            full = advanceRow(oris, full, files, workers);
            at++;
        }
        for (int r = row + 1; r <= at; r++) {
            c.counts.push_back(1);
            std::cout << "row " << r << " states 1 words 0 seconds " << (int64_t)(before + elapsed()) << "\n";
        }
        printCounts(c.counts);
        std::cout << "dead " << std::max(at, row) << "\n" << std::flush;
        throw Finished{0};
    };
    // the summary of the automaton kept() or keptNext() just returned, when they computed it (one pass fewer)
    std::optional<RowSummary> known;
    // the kept part of a row's full set; an empty kept part ends the run with the exact death row
    auto kept = [&](LayeredDfa full, int row) -> LayeredDfa {
        if (look.depth() == 0 || countWords(full, W) == 0) return full;
        auto t = std::chrono::steady_clock::now();
        const uint64_t fullStates = full.size();
        LayeredDfa k = look.keep(std::move(full), W, files, workers);
        std::cerr << "    kept " << k.size() << " of " << fullStates << " states (largest window layer " << look.peak()
                  << ", " << std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() << " s)\n" << std::flush;
        known = summarize(k, W);
        if (known->words > 0) return k;
        c.counts.push_back(1);
        std::cout << "row " << row << " states 1 words 0 seconds " << (int64_t)(before + elapsed()) << "\n";
        k.reset();
        deathAt(row);
        return k;
    };
    // the next row's kept set: pruned while it is built when the window filter applies; otherwise, or when
    // nothing is kept or a symbol is outside the filter's alphabet, built in full and pruned afterwards
    auto keptNext = [&](LayeredDfa& d, int row) -> LayeredDfa {
        if (const WindowFilter* f = look.onlineFilter(d, W, workers)) {
            bool uncovered = false;
            LayeredDfa k = advanceRow(oris, d, files, workers, f, &uncovered);
            const auto tSummary = std::chrono::steady_clock::now();
            RowSummary summary = uncovered ? RowSummary{} : summarize(k, W);
            std::cerr << "    seconds: summary " << std::chrono::duration<double>(std::chrono::steady_clock::now() - tSummary).count() << "\n";
            if (!uncovered && summary.words > 0) {
                known = summary;
                d.reset();
                std::cerr << "    kept " << k.size() << " states (pruned while built)\n" << std::flush;
                return k;
            }
        }
        return kept(advanceRow(oris, d, files, workers), row);
    };
    std::cout << "lookahead " << lookahead << "\n";
    if (resuming) {
        before = c.seconds;
        std::cout << "start " << c.row << "\n" << std::flush;
    } else {
        c.width = W;
        c.startRow = opt.startRow;
        c.pieceKey = key;
        auto [row, full] = firstRow(oris, opt.startRow, W, files);
        c.row = row;
        std::cout << "start " << c.row << "\n" << std::flush;
        c.lang = kept(std::move(full), row);
    }
    std::map<std::pair<uint64_t, uint64_t>, int32_t> seen;
    for (auto& s : c.seen) seen.emplace(std::make_pair(s.h1, s.h2), s.row);
    std::map<int32_t, std::vector<uint64_t>> smallForms;  // rows of this run, not those of a resumed checkpoint
    // A row whose hash matched an earlier row that was not kept: rows are a function of the row before, so if
    // the two rows are equal, the row one period later equals this one, and comparing those proves the repeat
    // without recomputing the earlier row. Not checkpointed: a resumed run meets the next match and starts over.
    struct PendingRepeat {
        int32_t row;
        int32_t period;
        LayeredDfa lang;
    };
    std::optional<PendingRepeat> pending;

    while (true) {
        LayeredDfa& d = c.lang;
        if (!opt.dumpDir.empty()) dumpLanguage(d, opt.dumpDir, c.row);
        const RowSummary summary = known ? *known : summarize(d, W);
        known.reset();
        const double words = summary.words;
        c.counts.push_back(d.size());
        std::cout << "row " << c.row << " states " << d.size() << " words " << words << " seconds "
                  << (int64_t)(before + elapsed()) << "\n" << std::flush;
        if (words == 0) {
            printCounts(c.counts);
            std::cout << "dead " << c.row << "\n" << std::flush;
            return 0;
        }
        if (c.row > 0 && summary.flat) {
            printCounts(c.counts);
            std::cout << "rectangle " << c.row << "\n" << std::flush;
            return 0;
        }
        if (pending && c.row == pending->row + pending->period) {
            if (sameLanguage(pending->lang, d)) {
                printCounts(c.counts);
                std::cout << "forever " << pending->row << " " << c.row << "\n" << std::flush;
                return 0;
            }
            std::cerr << "hash collision between rows " << pending->row - pending->period << " and " << pending->row
                      << "\n" << std::flush;
            pending.reset();
        }
        const auto h = summary.hash;
        if (auto it = seen.find(h); it != seen.end()) {
            const int32_t earlier = it->second;
            if (auto stored = smallForms.find(earlier); stored != smallForms.end()) {
                if (d.size() <= opt.smallRows && stored->second == canonicalForm(d)) {
                    printCounts(c.counts);
                    std::cout << "forever " << earlier << " " << c.row << "\n" << std::flush;
                    return 0;
                }
                std::cerr << "hash collision between rows " << earlier << " and " << c.row << "\n" << std::flush;
            } else if (!pending) {
                std::cerr << "    row " << c.row << " has the hash of row " << earlier << ": confirming by stepping "
                          << c.row - earlier << " more rows\n" << std::flush;
                pending = PendingRepeat{c.row, c.row - earlier, d.copy(files.fresh())};
            }
        }
        seen.emplace(h, c.row);
        c.seen.push_back({c.row, h.first, h.second});
        if (d.size() <= opt.smallRows) smallForms.emplace(c.row, canonicalForm(d));
        if (lookahead > 0) {
            recent.erase(recent.begin(), recent.lower_bound(c.row - lookahead + 1));
            if (d.size() <= RECENT_ROW_STATES) recent.emplace(c.row, d.copy(files.fresh()));
        }
        c.lang = keptNext(d, c.row + 1);
        c.row++;
        c.seconds = before + elapsed();
        if (keepCheckpoints) saveCheckpoint(c, opt.checkpoint);
    }
}

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const Finished& finished) {
        return finished.code;
    }
}
