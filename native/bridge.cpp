// Windows x64, Stellaris 4.6.2. Data-only pump hook and temporary RunUntil speed.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <new>
#include <iterator>
#include <charconv>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <memory>
#include <memory_resource>
#include <excpt.h>

#ifndef BRIDGE_HOST_TEST
namespace headless {
bool start(uint64_t,DWORD);
bool owns_render_slot(uint64_t);
void reload_stage(unsigned);
void reload_block(unsigned);
void driver(bool);
void pump();
void shutdown(uint64_t);
}
#endif

namespace {
using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i64 = int64_t;
constexpr u32 max_bytes = 16 << 20;
// MinGW UCRT64: link with -shared -O3 -std=c++20 -static. A leading
// -lwinpthread followed by -Bdynamic leaves libstdc++'s mutex imports dynamic.
enum Command : u32 { Ping = 1, ReadBatch = 2, ExecVM = 3, Unhook = 4,
                     BatchCheck = 5, SnapEconomy = 6, SnapCountries = 7, SnapState = 8,
                     RunUntil = 9, DrainCommands = 10, EvalDynamic = 11,
                     LoadSave = 12, Rebind = 13, RenderMode = 14, ProfileHeap = 16,
                     ShareSources = 17, LabLoad = 18 };
struct Header { u32 command, size, timeout_ms; };
struct Reply { int32_t status; u32 size; };
static_assert(sizeof(Header) == 12 && sizeof(Reply) == 8 && sizeof(void*) == 8);
enum Error { Invalid = -1, Memory = -2, Timeout = -3, Division = -4, Limit = -5, Yield = -6,
             Reloading = -7, Cancelled = -8 };
enum Op : u8 {
    Push = 1, Get, Put, Load, Store, Cast, Drop, Neg, Not, Inv, Bool, Jump, Jz, Jnz,
    Call, EmitText, EmitFmt, Quit, WaitCond,
    Add, Sub, Mul, Div, Mod, And, Or, Xor, Shl, Shr, Eq, Ne, Lt, Le, Gt, Ge
};
enum Type : u8 { Void, I8, U8, I16, U16, I32, U32, I64, U64, F32, F64 };
constexpr u8 widths[] = {0, 1, 1, 2, 2, 4, 4, 8, 8, 4, 8};
constexpr u64 pump_rva = 0x1f6e7b0, caller_rva = 0x1f83816;
u64 base;
HMODULE self_module;
std::atomic<DWORD> main_tid{};
void** slot;
using Pump = void (*)(void*);
Pump original;
static bool cpu_lab=false;

struct Value {
    u64 bits;
    u8 type;

    static Value raw(u64 n, u8 t) {
        switch (t) {
        case Void: n = 0; break;
        case I8: n = int8_t(n); break;
        case U8: n = u8(n); break;
        case I16: n = int16_t(n); break;
        case U16: n = uint16_t(n); break;
        case I32: n = int32_t(n); break;
        case U32: case F32: n = u32(n); break;
        }
        return {n, t};
    }
    static Value real(double d, u8 t) {
        if (t == F32) return {std::bit_cast<u32>(float(d)), F32};
        return {std::bit_cast<u64>(d), F64};
    }
    double number() const {
        if (type == F32) return std::bit_cast<float>(u32(bits));
        if (type == F64) return std::bit_cast<double>(bits);
        return type % 2 ? double(i64(bits)) : double(bits);
    }
    Value as(u8 t) const {
        if (t == type) return *this;
        if (t >= F32) return real(number(), t);
        if (type < F32) return raw(bits, t);
        return raw(t % 2 ? u64(i64(number())) : u64(number()), t);
    }
    bool truth() const { return type >= F32 ? number() != 0 : bits != 0; }
};

template<class T> bool compare(u8 op, T x, T y) {
    switch (op) {
    case Eq: return x == y;
    case Ne: return x != y;
    case Lt: return x < y;
    case Le: return x <= y;
    case Gt: return x > y;
    default: return x >= y;
    }
}

int binary(u8 op, Value& a, Value b) {
    // Integral promotion, then the usual arithmetic conversions (Windows LLP64).
    u8 t = std::max<u8>(I32, a.type);
    if (op != Shl && op != Shr) t = std::max(t, b.type);
    if (t >= F32) {
        double x = a.as(t).number(), y = b.as(t).number();
        if (op >= Eq) a = {compare(op, x, y), I32};
        else if (op == Add) a = Value::real(x + y, t);
        else if (op == Sub) a = Value::real(x - y, t);
        else if (op == Mul) a = Value::real(x * y, t);
        else if (op == Div) a = Value::real(x / y, t);
        else return Invalid;
        return 0;
    }
    u64 x = a.as(t).bits, y = b.as(t).bits;
    bool sign = t == I32 || t == I64;
    if (op >= Eq) {
        a = {sign ? compare(op, i64(x), i64(y)) : compare(op, x, y), I32};
        return 0;
    }
    switch (op) {
    case Add: x += y; break;
    case Sub: x -= y; break;
    case Mul: x *= y; break;
    case Div: case Mod:
        if (!y || (sign && i64(x) == INT64_MIN && i64(y) == -1)) return Division;
        if (sign) x = op == Div ? i64(x) / i64(y) : i64(x) % i64(y);
        else x = op == Div ? x / y : x % y;
        break;
    case And: x &= y; break;
    case Or: x |= y; break;
    case Xor: x ^= y; break;
    case Shl: x <<= y & 63; break;
    case Shr: x = sign ? u64(i64(x) >> (y & 63)) : x >> (y & 63); break;
    default: return Invalid;
    }
    a = Value::raw(x, t);
    return 0;
}

// Win64 allocates one 8-byte slot per argument. Select the register class
// independently for positions 0..3. Float payloads occupy the low 32 bits
// of the XMM lane. The remaining four slots are passed on the stack.
template<class... Args>
Value invoke(u64 address, u8 ret, const Value* values, Args... args) {
    if constexpr (sizeof...(Args) < 4) {
        auto v = values[sizeof...(Args)];
        if (v.type >= F32)
            return invoke(address, ret, values, args..., std::bit_cast<double>(v.bits));
        return invoke(address, ret, values, args..., v.bits);
    } else {
        auto run = [&]<class R>() {
            using Fn = R (*)(Args..., u64, u64, u64, u64);
            return reinterpret_cast<Fn>(address)(args..., values[4].bits,
                values[5].bits, values[6].bits, values[7].bits);
        };
        if (ret == F32) return Value::real(run.template operator()<float>(), ret);
        if (ret == F64) return Value::real(run.template operator()<double>(), ret);
        if (ret == Void) {
            run.template operator()<void>();
            return {};
        }
        return Value::raw(run.template operator()<u64>(), ret);
    }
}

struct Advance;
struct World {
    u64 generation, game, idler, app, db, country;
    bool operator==(const World&) const = default;
};
World bound_world{};
std::atomic<bool> reloading{};
HANDLE cancel_advance;
struct Drain {
    u64 session = 0, backend = 0;
    u32 minimum = 1;
    // The pipe can report a timeout even when callbacks stop entirely.
    std::atomic<u32> frames{0}, sequence{0};
    std::atomic<i64> executions{0};
    bool supported = true;
    bool verifying_gap = false;
    u32 last_sequence = 0;
    i64 last_executions = 0;
    bool settled(u32 next, i64 done) {
        // Mode 2 can expose empty queues one frame before the last
        // commands execute. In the normal one-based case there is no gap.
        // Other counter origins must still settle across two idle pumps.
        bool stable = verifying_gap && next == last_sequence && done == last_executions;
        verifying_gap = next != u32(done) + 1u;
        last_sequence = next;
        last_executions = done;
        return !verifying_gap || stable;
    }
    int step();
    void reply(std::string& out, bool drained) const;
};
// The worker and an in-flight pump each hold one reference. A timeout can
// remove the queue entry without freeing memory still used by a native call.
struct Job {
    LONG refs = 1;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    u64 deadline = 0, caller = base + caller_rva;
    u32 command = 0, size = 0, pc = 0, sp = 0;
    bool lab_load = false;
    unsigned busy_frames = 0;
    u8* code = nullptr;
    char* output = nullptr;
    std::string json;
    std::unique_ptr<Advance> advance;
    int saved_ticks = 0;
    void restore_ticks();
    ~Job() { restore_ticks(); }
    Drain drain;
    World candidate{};
    u64 first_frame = 0;
    u64 accepted_frame = 0;
    unsigned valid_frames = 0;
    u32 used = 0, capacity = 0;
    int status = 0;
    Value regs[256] = {{base, U64}, {1, I32}, {base + pump_rva, U64}, {u64(&caller), U64}};
    Value stack[64]{};

    void release() {
        if (!InterlockedDecrement(&refs)) {
            if (done) CloseHandle(done);
            std::free(output);
            this->~Job();
            std::free(this);
        }
    }
    bool reserve(u32 n) {
        if (n > max_bytes - used) return false;
        if (used + n > capacity) {
            capacity = std::max<u32>(4096, std::max(used + n, capacity * 2));
            auto p = (char*)std::realloc(output, capacity);
            if (!p) return false;
            output = p;
        }
        return true;
    }
    bool append(const void* data, u32 n) {
        if (!reserve(n)) return false;
        if (n) std::memcpy(output + used, data, n);
        used += n;
        return true;
    }
    template<class T> T next() {
        if (size - pc < sizeof(T)) {
            status = Invalid;
            return {};
        }
        T value;
        std::memcpy(&value, code + pc, sizeof(T));
        pc += sizeof(T);
        return value;
    }
    u8 type() {
        u8 t = next<u8>();
        if (t <= F64) return t;
        status = Invalid;
        return Void;
    }
    Value pop() {
        if (sp) return stack[--sp];
        status = Invalid;
        return {};
    }
    void push(Value v) {
        if (sp == std::size(stack)) status = Invalid;
        else stack[sp++] = v;
    }

    // Cache a contiguous readable region only within this batch. VM loads
    // can cross native calls that free objects, so use checked reads there.
    int read_batch() {
        if (size % 12) return Invalid;
        u64 first = 0, end = 0;
        while (pc < size) {
            auto address = next<u64>();
            auto n = next<u32>();
            if (!reserve(n)) return Limit;
            if (!n) continue;
            if (address < first || address >= end || n > end - address) {
                MEMORY_BASIC_INFORMATION m{};
                if (!VirtualQuery((void*)address, &m, sizeof m) || m.State != MEM_COMMIT ||
                    (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return Memory;
                first = u64(m.BaseAddress);
                end = first + m.RegionSize;
            }
            if (n <= end - address) std::memcpy(output + used, (void*)address, n);
            else if (!ReadProcessMemory(GetCurrentProcess(), (void*)address,
                                       output + used, n, nullptr)) return Memory;
            used += n;
            if (pc % (256 * 12) == 0 && GetTickCount64() >= deadline) return Timeout;
        }
        return 0;
    }
    int format(Value v) {
        u8 spec = next<u8>(), width = next<u8>(), precision = next<u8>();
        char buf[432];
        int len;
        if (spec == 'f' || spec == 'g') {
            if (precision > 99) return Invalid;
            len = std::snprintf(buf, sizeof buf, spec == 'f' ? "%.*f" : "%.*g",
                                int(precision), v.number());
        } else if (spec == 'd' || spec == 'i') {
            len = std::snprintf(buf, sizeof buf, "%lld", i64(v.as(width == 64 ? I64 : I32).bits));
        } else {
            auto fmt = spec == 'x' ? "%llx" : spec == 'X' ? "%llX" : "%llu";
            len = std::snprintf(buf, sizeof buf, fmt, v.as(width == 64 ? U64 : U32).bits);
        }
        if (len < 0 || size_t(len) >= sizeof buf || status) return Invalid;
        return append(buf, len) ? 0 : Limit;
    }

    // Yield preserves the program counter, slots, stack and output until the next pump.
    int step() {
        if (GetTickCount64() >= deadline) return Timeout;
        if (command == ReadBatch) return read_batch();
        unsigned count = 0;
        while (pc < size && !status) {
            if ((++count & 1023) == 0 && GetTickCount64() >= deadline) return Timeout;
            u8 op = next<u8>();
            switch (op) {
            case Push: {
                u8 t = type();
                push(Value::raw(next<u64>(), t));
                break;
            }
            case Get: push(regs[next<u8>()]); break;
            case Put: regs[next<u8>()] = pop(); break;
            case Load: {
                u8 t = type();
                u64 data = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), (void*)pop().bits, &data,
                                       widths[t], nullptr)) return Memory;
                push(Value::raw(data, t));
                break;
            }
            case Store: {
                u8 t = type();
                auto data = pop().as(t);
                void* dst = (void*)pop().bits;
                MEMORY_BASIC_INFORMATION m{};
                if (status || !VirtualQuery(dst, &m, sizeof m) ||
                    (m.Protect != PAGE_READWRITE && m.Protect != PAGE_WRITECOPY) ||
                    u64(dst) + widths[t] > u64(m.BaseAddress) + m.RegionSize) return Memory;
                std::memcpy(dst, &data.bits, widths[t]);
                break;
            }
            case Cast: push(pop().as(type())); break;
            case Drop: pop(); break;
            case Neg: case Inv: {
                Value v = pop();
                if (v.type >= F32 && op == Neg) push(Value::real(-v.number(), v.type));
                else push(Value::raw(op == Neg ? -v.bits : ~v.bits, std::max<u8>(v.type, I32)));
                break;
            }
            case Not: case Bool: push({pop().truth() == (op == Bool), I32}); break;
            case Jump: case Jz: case Jnz: {
                auto target = next<u32>();
                if (target > size) return Invalid;
                if (op == Jump || pop().truth() == (op == Jnz)) pc = target;
                break;
            }
            case Call: {
                if (GetTickCount64() >= deadline) return Timeout;
                u8 ret = type(), n = next<u8>();
                if (n > 8 || sp <= n || status) return Invalid;
                Value args[8]{};
                while (n) args[--n] = pop();
                auto fn = pop().bits;
                if (!fn) return Memory;
                push(invoke(fn, ret, args));
                // A native call cannot be interrupted. Don't execute subsequent
                // stores or posts if the worker already timed out during it.
                if (GetTickCount64() >= deadline) return Timeout;
                break;
            }
            case EmitText: {
                auto n = next<uint16_t>();
                if (n > size - pc) return Invalid;
                if (!append(code + pc, n)) return Limit;
                pc += n;
                break;
            }
            case EmitFmt: status = format(pop()); break;
            case Quit: {
                auto rc = next<int32_t>();
                return status || rc < 0 ? Invalid : rc;
            }
            case WaitCond: return Yield;
            default: {
                if (op < Add || op > Ge || sp < 2) return Invalid;
                auto rhs = pop();
                status = binary(op, stack[sp - 1], rhs);
            }
            }
        }
        if (status) return status;
        return sp ? Invalid : 0;
    }
};

// One Win64 SEH frame per operation. No process-wide VEH and no longjmp
// through C++ owners. Keep the buffer and scratch vectors in the caller.
extern "C" int bridge_filter(EXCEPTION_POINTERS* e, void*) {
    switch (e->ExceptionRecord->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION: case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW: case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_PRIV_INSTRUCTION: case 0xe06d7363: // MSVC exception
        return EXCEPTION_EXECUTE_HANDLER;
    default: return EXCEPTION_CONTINUE_SEARCH;
    }
}

__attribute__((noipa)) int guarded(int (*fn)(void*), void* arg) {
    volatile int result = Memory;
    __try1(bridge_filter)
    result = fn(arg);
    __except1
    return result;
}

using Text = std::string_view;
constexpr u32 empty = UINT32_MAX;
constexpr int scale = 100000, day_one = 62808000;

template<class T> T load(u64 p) {
    T v;
    std::memcpy(&v, (const void*)p, sizeof v);
    return v;
}
template<class T> void put(u64 p, T v) { std::memcpy((void*)p, &v, sizeof v); }
u64 ptr(u64 p, u32 off = 0) { return p ? load<u64>(p + off) : 0; }
u32 id(u64 p, u32 off = 0) { return p ? load<u32>(p + off) : empty; }
int num(u64 p, u32 off) { return p ? load<int>(p + off) : 0; }
u8 byte(u64 p, u32 off) { return p ? load<u8>(p + off) : 0; }
i64 raw(u64 p, u32 off) { return p ? load<i64>(p + off) : 0; }
i64 power(u64 p, u32 off) { return (__int128(raw(p, off)) * scale) / 32768; }
u64 global(u32 rva) { return ptr(base + rva); }

struct Rows {
    u64 data;
    u32 count, stride;
    struct Iterator {
        u64 p;
        u32 step;
        u64 operator*() const { return p; }
        void operator++() { p += step; }
        bool operator!=(Iterator other) const { return p != other.p; }
    };
    Iterator begin() const { return {data, stride}; }
    Iterator end() const { return {data + count * stride, stride}; }
};
Rows rows(u64 p, u32 off, u32 stride) {
    u32 n = num(p, off + 12);
    if (!n || n > max_bytes / stride) return {};
    u64 data = ptr(p, off);
    return data ? Rows{data, n, stride} : Rows{};
}
template<class F> void each_id(u64 p, u32 off, F f) {
    for (auto r : rows(p, off, 4)) if (id(r) != empty) f(id(r));
}
bool contains_id(u64 p, u32 off, u32 value) {
    for (auto r : rows(p, off, 4)) if (id(r) == value) return true;
    return false;
}

// native_mem.POOLS. Slot index uses only the low 24 bits, lookup compares
// the full generation-bearing handle. Enumeration keeps pool order.
enum Pool { Country, Colony, Planet, Building, District, Zone, Slot, Deposit, Queue,
    Item, Fleet, Template, Ship, Design, Starbase, System, Site, Rift, Leader,
    Position, Sector, Species, Situation, Contact, Federation, War, Faction,
    Focus, Mega, Network, Operation, Agreement, PopJob, Bypass, Army, PopGroup,
    Exhibit, Contract, PoolCount };
constexpr struct PoolSpec { u32 rva, ref; } pools[] = {
    {0x335A1E8,0x20}, {0x335A388,0x10}, {0x335A360,0x18}, {0x335A270,8},
    {0x335A278,8}, {0x335A350,8}, {0x335A128,0x10}, {0x335A200,0x10},
    {0x335A118,8}, {0x335A148,8}, {0x3357BA0,0x30}, {0x335A290,8},
    {0x335A1C8,0x18}, {0x3359B10,0x10}, {0x335A1F8,8}, {0x335A398,8},
    {0x335A100,8}, {0x335A220,8}, {0x335A358,0x20}, {0x335A150,8},
    {0x335A208,8}, {0x335A1E0,0x10}, {0x335A250,8}, {0x335A108,8},
    {0x335A218,8}, {0x335A280,0x20}, {0x335A210,8}, {0x335A180,0x10},
    {0x335A1F0,8}, {0x335A240,8}, {0x335A110,8}, {0x335A0E8,8},
    {0x335A238,0x10}, {0x335A228,8}, {0x335A1D8,0x10}, {0x335A1D0,0x10},
    {0x335A230,0x10}, {0x335A260,8}
};
static_assert(std::size(pools) == PoolCount);

struct Tables {
    struct Table { u64 entries; u32 count; } tables[PoolCount]{};
    Table table(Pool pool) {
        auto& t = tables[pool];
        if (!t.entries) {
            auto db = global(pools[pool].rva);
            if (db && id(db, 0x20) <= max_bytes / 16)
                t = {ptr(db, 0x18), id(db, 0x20)};
        }
        return t;
    }
    u64 get(Pool pool, u32 ref) {
        if (ref == empty) return 0;
        auto t = table(pool);
        u32 index = ref & 0xffffff;
        if (!t.entries || index >= t.count) return 0;
        auto p = ptr(t.entries, index * 16 + 8);
        return id(p, pools[pool].ref) == ref ? p : 0;
    }
    template<class F> void all(Pool pool, F f) {
        auto t = table(pool);
        if (!t.entries) return;
        for (u32 i = 0; i < t.count; ++i) {
            auto p = ptr(t.entries, i * 16 + 8);
            auto ref = id(p, pools[pool].ref);
            if (ref != empty && (ref & 0xffffff) == i) f(ref, p);
        }
    }
    u64 ship_size(u32 did) {
        auto d = get(Design, did);
        return num(d, 0x2c) > 0 ? ptr(ptr(d, 0x20), 8) : 0;
    }
    u64 station_fleet(u64 station) {
        return get(Fleet, id(get(Ship, id(station, 0x98)), 0xa58));
    }
};

bool in_combat(u64 f) {
    // in_combat_with vector length. The start date at 0x808 survives combat.
    return num(f, 0x7b4) > 0;
}
constexpr Text areas[] = {"physics", "society", "engineering"};
int research_count(u64 c, u32 i) { return num(c, 0x1aa0 + 24 * i + 0x5c); }

bool key_chars(Text s) {
    if (s.empty()) return false;
    for (unsigned char ch : s)
        if (!(ch >= 'a' && ch <= 'z') && !(ch >= 'A' && ch <= 'Z') &&
            !(ch >= '0' && ch <= '9') && ch != '_' && ch != '.' && ch != '-') return false;
    return true;
}


// BatchCheck: <BIQ (kind,count,country), then
// 1: <8IBI (factory,vt,valid,dtor,actor,fixed,value,var,mode,var2), items
//    <Q, <I, <H + ASCII bytes, or <QQ respectively. UINT32_MAX skips actor/fixed.
// 2: <IIIB (queue,factory,vt,n), n * <HBQ, <HB, count * <Q
// 3: <I (target), count * <II (token,vt). Reply: count bytes, no prefix.
// 4 (CPU lab only): <6Q generation,game,idler,country DB,seat DB,array,
// then count * <BIQ (0,index,definition) or (1,position,leader).
template<class R, class... A> R call(u32 rva, A... args) {
#ifdef BRIDGE_HOST_TEST
    return reinterpret_cast<R (*)(A...)>(host_function(rva))(args...);
#else
    return reinterpret_cast<R (*)(A...)>(base + rva)(args...);
#endif
}
bool code_rva(u32 rva) { return rva >= 0x1000 && rva < 0x23fc2e0; }
bool vt_rva(u32 rva) {
    // Vtable slots [0..8] must fit in the image's .rdata section.
    return rva >= 0x23fd000 && rva <= 0x2a1c10c - 9 * sizeof(u64) && !(rva & 7);
}

// The 4.6.2 default factories pass their allocation size directly to operator
// new (mov ecx, size / call rel32). Bound writes by that size, not a page.
u32 factory_size(u32 fac) {
    if (!code_rva(fac)) return 0;
    for (u32 k = fac; k < fac + 32; ++k) {
        if (byte(base, k) == 0xb9 && byte(base, k + 5) == 0xe8 &&
            k + 10 + num(base, k + 6) == 0x21ecda0) return id(base, k + 1);
    }
    return 0;
}

struct Batch : Tables {
    Job& j;
    u32 count, player;
    u64 country, cmd = 0, child = 0;
    u32 valid, dtor;
    int council_stage = 0;
    explicit Batch(Job& job) : j(job) {}

    // Ownership passes to the command only after checking the child's vptr.
    // Clear each slot before destroying it, including on the SEH error path.
    int cleanup() {
        if (child) {
            u64 p = child;
            child = 0;
            u64 vt = ptr(p);
            if (vt - base <= UINT32_MAX && vt_rva(vt - base)) {
                auto fn = ptr(vt);
                if (fn - base <= UINT32_MAX && code_rva(fn - base)) call<void>(fn - base, p, 1);
            }
        }
        if (cmd) {
            u64 p = cmd;
            cmd = 0;
            call<void>(dtor, p, 1);
        }
        return 0;
    }
    bool command_type(u32 vt, u32 check, u32 destroy) {
        valid = check;
        dtor = destroy;
        return vt_rva(vt) && code_rva(valid) && code_rva(dtor) &&
               global(vt) == base + dtor && global(vt + 64) == base + valid;
    }
    bool create(u32 fac, u32 vt) {
        u64 p = call<u64>(fac);
        if (!p || ptr(p) != base + vt) {
            if (p) {
                cleanup();
                child = p;
            }
            return false;
        }
        cmd = p;
        return true;
    }
    void check() {
        // _finish passes a null optional diagnostic sink. A pointer to a raw
        // integer here would not be a constructed game error string.
        j.output[j.used++] = call<u8>(valid, cmd, nullptr) != 0;
        cleanup();
    }
    bool exact(u32 width) const {
        return !j.status && u64(count) * width == j.size - j.pc;
    }
    Text key() {
        auto n = j.next<uint16_t>();
        if (!n || n > 256 || n > j.size - j.pc) return {};
        auto p = j.code + j.pc;
        j.pc += n;
        return {(const char*)p, n};
    }
    bool assign(u64 dst, Text s) {
        u64 cap = s.size() | 15;
        u64 data = dst;
        if (cap >= 16) {
            data = call<u64>(0x21ecda0, cap + 1);
            if (!data) return false;
            put(dst, data);
        } else std::memset((void*)dst, 0, 16);
        std::memcpy((void*)data, s.data(), s.size());
        put(data + s.size(), u8(0));
        put(dst + 16, u64(s.size()));
        put(dst + 24, cap);
        return true;
    }
    int simple() {
        u32 fac = j.next<u32>(), vt = j.next<u32>();
        u32 test = j.next<u32>(), destroy = j.next<u32>();
        u32 actor = j.next<u32>(), fixed = j.next<u32>(), value = j.next<u32>();
        u32 var = j.next<u32>(), mode = j.next<u8>(), var2 = j.next<u32>();
        constexpr u32 width[] = {8, 4, 32, 8};
        u32 size = factory_size(fac);
        if (j.status || mode > 3 || !size || !command_type(vt, test, destroy)) return Invalid;
        struct Field { u32 off, n; };
        Field fields[] = {{actor,4}, {fixed,4}, {var,width[mode]}, {mode == 3 ? var2 : empty,8}};
        if (var == empty || (mode == 3 && var2 == empty)) return Invalid;
        for (auto& a : fields) {
            if (a.off == empty) continue;
            if (a.off < 0x20 || a.off > size || a.n > size - a.off) return Invalid;
            for (auto& b : fields)
                if (&a != &b && b.off != empty && a.off < b.off + b.n && b.off < a.off + a.n)
                    return Invalid;
        }
        if (mode == 2) {
            u32 start = j.pc;
            for (u32 i = 0; i < count; ++i) if (!key_chars(key())) return Invalid;
            if (j.status || j.pc != j.size) return Invalid;
            j.pc = start;
        } else if (!exact(mode == 3 ? 16 : width[mode])) return Invalid;

        for (u32 i = 0; i < count; ++i) {
            if (GetTickCount64() >= j.deadline) return Timeout;
            if (!create(fac, vt)) return Memory;
            if (actor != empty) put(cmd + actor, player);
            if (fixed != empty) put(cmd + fixed, value);
            if (vt == 0x2585618) put(cmd + 0x2c, u8(0)); // enact_decision
            if (mode == 2) {
                if (!assign(cmd + var, key())) return Memory;
            } else if (mode == 1) put(cmd + var, j.next<u32>());
            else {
                put(cmd + var, j.next<u64>());
                if (mode == 3) put(cmd + var2, j.next<u64>());
            }
            check();
        }
        return 0;
    }

    int products() {
        u32 queue = j.next<u32>(), fac = j.next<u32>(), vt = j.next<u32>();
        u32 n = j.next<u8>(), size = factory_size(fac);
        struct Write { u32 off, width; u64 val; } fields[256];
        if (!size || !vt_rva(vt) || !command_type(0x25b7800, 0xbdc3b0, 0xbdc1c0)) return Invalid;
        for (u32 i = 0; i <= n; ++i) {
            auto& w = fields[i];
            w.off = j.next<uint16_t>();
            w.width = j.next<u8>();
            w.val = i < n ? j.next<u64>() : 0;
            if (j.status || (w.width != 4 && w.width != 8) || w.off < 8 ||
                w.off > size || w.width > size - w.off) return Invalid;
            for (u32 k = 0; k < i; ++k)
                if (fields[k].off < w.off + w.width && w.off < fields[k].off + fields[k].width)
                    return Invalid;
        }
        if (!exact(8) || !get(Queue, queue)) return Invalid;
        bool embedded = fac == 0x9e3720 || fac == 0x298420;
        bool ship = fac == 0x9e3c40 || fac == 0xc1fe70;
        if ((embedded || ship) && (fields[n].off != 0x538 || fields[n].width != 4)) return Invalid;
        for (u32 i = 0; i < count; ++i) {
            if (GetTickCount64() >= j.deadline) return Timeout;
            fields[n].val = j.next<u64>();
            u32 design = fields[n].val;
            if (embedded || ship) {
                auto d = get(Design, design);
                if (!d || (embedded && num(d, 0x2c) <= 0)) return Invalid;
            }
            child = call<u64>(fac);
            if (!child || ptr(child) != base + vt) return Memory;
            for (u32 k = 0; k <= n; ++k) {
                auto& w = fields[k];
                if (embedded && k == n) {
                    if (ptr(child, 8) != base + 0x25340b8) return Memory;
                    call<void>(0xdf19c0, child + 8, design);
                } else std::memcpy((void*)(child + w.off), &w.val, w.width);
            }
            if (ship) put(child + 0x544, u8(2));
            if (!create(0xbde330, 0x25b7800)) return Memory;
            put(cmd + 0x20, child);
            child = 0;
            put(cmd + 0x28, player);
            put(cmd + 0x2c, queue);
            check();
        }
        return 0;
    }
    int diplomacy() {
        u32 target = j.next<u32>();
        auto other = get(Country, target);
        // 4.6.2 proposal vtable slots [8] and [0], as in native_diplomacy._finish.
        if (!exact(8) || !other || !command_type(0x25ab810, 0xaffbf0, 0xaffa20)) return Invalid;
        for (u32 i = 0; i < count; ++i) {
            if (GetTickCount64() >= j.deadline) return Timeout;
            u32 token = j.next<u32>(), vt = j.next<u32>();
            if (!vt_rva(vt) || token == 0x2d7f || token == 0x2d80 ||
                token == 0x3081 || token == 0x3097) return Invalid; // needs extra terms
            if (!create(0xb01f50, 0x25ab810)) return Memory;
            if (token == 0x2eb2 || token == 0x2eb3 || token == 0x2ebe) {
                bool invite = token == 0x2ebe;
                u32 ctor = invite ? 0xad8040 : token == 0x2eb2 ? 0xc2e5a0 : 0xc30210;
                u64 scratch[2]{};
                u64 mem = call<u64>(0x21ecda0, u64(invite ? 184 : 488));
                if (!mem) return Memory;
                call<void>(ctor, mem, country, other, invite ? nullptr : scratch);
                child = mem;
            } else child = call<u64>(0xad1a40, token);
            if (!child || ptr(child) != base + vt) return Memory;
            put(cmd + 0x20, child);
            u64 action = child;
            child = 0;
            put(action + 0x20, player);
            put(action + 0x24, target);
            check();
        }
        return 0;
    }
    // The old VM had no command owner between factory, IsValid and deleting
    // destructor. Keep it in Batch across the SEH boundary. Never post here.
    int council() {
        council_stage = 1;
        auto generation = j.next<u64>(), game = j.next<u64>(), app = j.next<u64>();
        auto db = j.next<u64>(), seats = j.next<u64>(), array = j.next<u64>();
        if (!cpu_lab || !count || !exact(13) || !game || !app || !db ||
            global(0x335a370) != generation || global(0x3359b98) != game ||
            global(0x335a3d8) != app || global(pools[Country].rva) != db ||
            (bound_world.country && generation != bound_world.generation) ||
            load<uint16_t>(app + 0x594) != 1 ||
            call<u64>(0x303740, game) != country || ptr(country, 0x1ab0) != country)
            return Invalid;
        auto writer = ptr(app, 0x1080);
        if (!writer) return Invalid;
        if (byte(writer, 0x68)) { j.pc = 0; return Yield; }
        struct Layout { u32 fac, vt, test, destroy, size; };
        constexpr Layout types[] = {{0x7a18f0,0x25883d8,0x78d950,0x1caf90,0x30},
                                    {0x7a1950,0x2588268,0x78dd20,0x1cafd0,0x28}};
        for (auto& t : types)
            if (factory_size(t.fac) != t.size || !command_type(t.vt, t.test, t.destroy))
                return Invalid;
        for (u32 i = 0; i < count; ++i) {
            if (GetTickCount64() >= j.deadline) return Timeout;
            council_stage = 2;
            auto kind = j.next<u8>();
            auto key = j.next<u32>();
            auto value = j.next<u64>();
            if (kind > 1 || (kind && value > UINT32_MAX)) return Invalid;
            if (!kind && (!seats || !array || !value || global(0x3357788) != seats ||
                ptr(seats, 0x58) != array || id(seats, 0x64) > 8192 ||
                key >= id(seats, 0x64) || ptr(array, 8 * key) != value ||
                byte(value, 0x71))) return Invalid;
            auto& t = types[kind];
            valid = t.test;
            dtor = t.destroy;
            council_stage = 3;
            if (!create(t.fac, t.vt)) return Memory;
            council_stage = 4;
            put(cmd + 0x20, kind ? key : player);
            if (kind) put(cmd + 0x24, u32(value));
            else put(cmd + 0x28, value);
            council_stage = 5;
            auto ok = call<u8>(valid, cmd, nullptr);
            council_stage = 6;
            cleanup();
            if (ok > 1) return Invalid;
            j.output[j.used++] = ok;
        }
        return 0;
    }
    int run() {
        u8 kind = j.next<u8>();
        if (kind == 4) council_stage = 1;
        count = j.next<u32>();
        country = j.next<u64>();
        if (j.status || !country || count > (j.size - j.pc) / 3) return Invalid;
        if (bound_world.country && country != bound_world.country) return Memory;
        player = id(country, 0x20);
        if (get(Country, player) != country) return Memory;
        if (!j.reserve(count)) return Limit;
        switch (kind) {
        case 1: return simple();
        case 2: return products();
        case 3: return diplomacy();
        case 4: return council();
        default: return Invalid;
        }
    }
};


// Stream into the final pipe buffer. Keys are literals, decimal IDs or
// validated identifiers. Only user-facing strings need UTF-8 repair.
struct JsonWriter {
    std::string& out;
    void sep() {
        if (out.size() > max_bytes) throw Limit;
        if (!out.empty() && out.back() != '{' && out.back() != '[' && out.back() != ':')
            out += ',';
    }
    void key(Text k) {
        sep();
        if (k.empty()) return;
        out += '"';
        out += k;
        out += "\":";
    }
    void obj(Text k = {}) { key(k); out += '{'; }
    void arr(Text k = {}) { key(k); out += '['; }
    void end_obj() { out += '}'; }
    void end_arr() { out += ']'; }
    void integer(auto n) {
        char buf[32];
        auto last = std::to_chars(buf, buf + sizeof buf, n).ptr;
        out.append(buf, last);
    }
    void index(u32 i) {
        sep();
        out += '"';
        integer(i);
        out += "\":";
    }
    void number(Text k, auto n) { key(k); integer(n); }
    void flag(Text k, bool b) { key(k); out += b ? "true" : "false"; }
    void ref(Text k, u32 v) {
        key(k);
        if (v == empty) out += "null";
        else integer(v);
    }
    void fixed(Text k, i64 v) {
        key(k);
        if (v < 0) out += '-';
        u64 mag = v < 0 ? 0 - u64(v) : u64(v);
        integer(mag / scale);
        out += '.';
        u32 part = mag % scale;
        for (int div = 10000; div; div /= 10) {
            out += char('0' + part / div);
            part %= div;
            if (!part) break;
        }
    }
    void str(Text k, Text s) {
        key(k);
        if (s.empty()) out += "null";
        else { out += '"'; out += s; out += '"'; }
    }
    void text(Text k, Text s, bool ascii = false) {
        if (s.empty()) return str(k, {});
        key(k);
        out += '"';
        constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < s.size();) {
            u8 c = s[i++];
            if (c < 32) {
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else if (c < 128) {
                if (c == '"' || c == '\\') out += '\\';
                out += char(c);
            } else {
                size_t start = i - 1;
                int need = ascii || c < 0xc2 || c > 0xf4 ? -1 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
                while (need > 0 && i < s.size()) {
                    u8 d = s[i];
                    if (d < 0x80 || d > 0xbf || (i == start + 1 &&
                        ((c == 0xe0 && d < 0xa0) || (c == 0xed && d >= 0xa0) ||
                         (c == 0xf0 && d < 0x90) || (c == 0xf4 && d >= 0x90)))) break;
                    ++i;
                    --need;
                }
                if (need) out += "\xef\xbf\xbd";
                else out.append(s.data() + start, i - start);
            }
        }
        out += '"';
    }
    void date(Text k, int stamp) {
        if (!stamp) return str(k, {});
        i64 ticks = i64(stamp) - day_one;
        i64 year = (ticks - (ticks < 0 ? 8639 : 0)) / 8640;
        int day = (ticks - year * 8640) / 24;
        key(k);
        out += '"';
        integer(2200 + year);
        for (int part : {1 + day / 30, 1 + day % 30}) {
            out += '.';
            out += char('0' + part / 10);
            out += char('0' + part % 10);
        }
        out += '"';
    }
    void ids(Text k, u64 p, u32 off) {
        arr(k);
        each_id(p, off, [&](u32 value) { number({}, value); });
        end_arr();
    }
};

using Ids = std::pmr::vector<u32>;
void sorted(Ids& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}
bool has(const Ids& v, u32 n) { return std::binary_search(v.begin(), v.end(), n); }
void collect(Ids& v, u64 p, u32 off) {
    v.clear();
    each_id(p, off, [&](u32 n) { v.push_back(n); });
    sorted(v);
}

Text string_at(u64 p, bool definition = false) {
    u64 size = ptr(p, 16), cap = ptr(p, 24);
    if (!size || size > cap || size > 4096 || (definition && (size > 256 || cap > 4096))) return {};
    u64 data = cap < 16 ? p : ptr(p);
    return data ? Text((const char*)data, size) : Text{};
}

// stage27_offsets.json, diplomacy.action_key. No runtime report dependency.
Text action_key(u32 token) {
    switch (token) {
        case 0x2A4E: return "action_form_research_agreement";
        case 0x2A51: return "action_break_research_agreement";
        case 0x2D7F: return "action_declare_war";
        case 0x2D80: return "action_offer_peace";
        case 0x2E8D: return "action_invite_to_alliance";
        case 0x2E8E: return "action_ask_to_join_alliance";
        case 0x2EB2: return "action_demand_subjugation";
        case 0x2EB3: return "action_ask_to_become_subjugated";
        case 0x2EB4: return "action_release_vassal";
        case 0x2EB5: return "action_ask_to_be_released_vassal";
        case 0x2EBC: return "action_leave_alliance";
        case 0x2EBD: return "action_form_federation";
        case 0x2EBE: return "action_invite_to_federation";
        case 0x2EBF: return "action_ask_to_join_federation";
        case 0x2EC0: return "action_leave_federation";
        case 0x3055: return "action_not_active_in_war";
        case 0x3073: return "action_request_war";
        case 0x3081: return "action_offer_trade_deal";
        case 0x3097: return "action_cancel_trade_deal";
        case 0x312D: return "action_initialized";
        case 0x321A: return "action_propose_invite";
        case 0x33B7: return "action_stack";
        case 0x33B9: return "action_sow_peace";
        case 0x33BA: return "action_embassy";
        case 0x33BB: return "action_make_rival";
        case 0x33BC: return "action_insult";
        case 0x3554: return "action_improve_relation";
        case 0x3555: return "action_harm_relation";
        case 0x355B: return "action_end_rivalry";
        case 0x355C: return "action_recall_embassy";
        case 0x35B4: return "action_demand_protectorate";
        case 0x35B5: return "action_ask_to_become_protectorate";
        case 0x35BB: return "action_ask_to_be_released_subject";
        case 0x35BC: return "action_release_subject";
        case 0x35D5: return "action_integrate_subject";
        case 0x35DA: return "action_cancel_subject_integration";
        case 0x36CD: return "action_close_borders";
        case 0x36CE: return "action_open_borders";
        case 0x36D5: return "action_form_defensive_pact";
        case 0x36D6: return "action_break_defensive_pact";
        case 0x3719: return "action_offer_federation_association_status";
        case 0x371A: return "action_revoke_federation_association_status";
        case 0x371B: return "action_ask_for_federation_association_status";
        case 0x371C: return "action_end_federation_association_status";
        case 0x37D1: return "action_ask_to_leave_federation";
        case 0x3B56: return "action_pledge_secret_fealty";
        case 0x3B57: return "action_propose_secret_fealty";
        case 0x3B58: return "action_break_secret_fealty";
        case 0x3B59: return "action_propose_to_break_secret_fealty";
        case 0x3C24: return "action_offer_peace_diplomacy_view";
        case 0x3C25: return "action_make_claims_diplomacy_view";
        case 0x3C78: return "action_type";
        case 0x3CFB: return "action_form_commercial_pact";
        case 0x3CFC: return "action_break_commercial_pact";
        case 0x3CFD: return "action_demand_subsidiary";
        case 0x3CFE: return "action_ask_to_become_subsidiary";
        case 0x3EAF: return "action_build_spy_network";
        case 0x3EB0: return "action_manage_spy_network";
        case 0x3EC0: return "action_ask_to_join_galactic_empire";
        case 0x3FF9: return "action_propose_agreement";
        case 0x4125: return "action_form_non_aggression_pact";
        case 0x4126: return "action_break_non_aggression_pact";
        case 0x4127: return "action_guarantee_independence";
        case 0x4128: return "action_break_guarantee";
        case 0x4129: return "action_support_independence";
        case 0x412A: return "action_break_support";
        case 0x412B: return "action_negotiate_existing_agreement";
        case 0x4135: return "action_vote_for_federation_law";
        case 0x4136: return "action_vote_for_federation_type";
        case 0x4137: return "action_kick_from_alliance";
        case 0x4138: return "action_kick_from_federation";
        case 0x413A: return "action_form_migration_pact";
        case 0x413B: return "action_break_migration_pact";
        case 0x413C: return "action_form_waystation_pact";
        case 0x413D: return "action_break_waystation_pact";
        case 0x4182: return "action_settings";
        case 0x41C5: return "action_add_imperial_council_member";
        case 0x41C6: return "action_remove_imperial_council_member";
        case 0x41C7: return "action_reveal_presence";
        case 0x41C8: return "action_societal_enlightenment";
        case 0x41C9: return "action_stop_societal_enlightenment";
        case 0x41CA: return "action_open_technological_enlightenment";
        case 0x41CB: return "action_stop_open_technological_enlightenment";
        case 0x41CC: return "action_stratified_technological_enlightenment";
        case 0x41CD: return "action_stop_stratified_technological_enlightenment";
        case 0x41CE: return "action_pre_ftl_trade";
        case 0x41CF: return "action_stop_pre_ftl_trade";
        case 0x42BD: return "action_open_pre_ftl_homeworld";
        case 0x449A: return "action_start_proxy_war";
        case 0x4724: return "action_invite_adopt_ideology";
        case 0x472F: return "action_declare_ideological_rival";
        case 0x4730: return "action_end_ideological_rivalry";
        case 0x474D: return "action_accept_trade_deal_vote";
        case 0x4757: return "action_value";
        default: return {};
    }
}

struct Snapshot : Tables, JsonWriter {
    // Scratch lives after the packet in the worker's allocation. No per-row
    // allocations. Large galaxies can spill into additional contiguous blocks.
    static u32 scratch_size(u32 cmd) {
        if (cmd == SnapState || cmd == EvalDynamic) return 128 << 10;
        if (cmd == SnapCountries || cmd == SnapEconomy) return 16 << 10;
        return 0;
    }
    Job& j;
    std::pmr::monotonic_buffer_resource scratch;
    u64 game, app, c;
    u32 player;
    int now;
    bool observer, galaxy;
    struct Name { u64 p; Text value; };
    Name names[1024]{};
    std::pmr::vector<Text> keys_tmp{&scratch}, resources{&scratch};
    struct Balance { i64 total; bool seen; };
    std::pmr::vector<Balance> totals{&scratch};
    Ids indices{&scratch}, tmp{&scratch}, owned_fleets{&scratch}, visible{&scratch};
    Ids visited{&scratch}, known{&scratch}, owned{&scratch}, surveyed{&scratch};
    Ids threats{&scratch}, systems{&scratch}, planets{&scratch};
    struct Station { u32 bid, sid, fid; u64 p; };
    std::pmr::vector<Station> stations{&scratch};
    struct PlanetRef { u32 system, planet; };
    std::pmr::vector<PlanetRef> locations{&scratch};
    struct Task { u32 fleet; i64 progress; };
    std::pmr::unordered_map<u32, Task> project_orders{&scratch}, anomaly_orders{&scratch};
    explicit Snapshot(Job& job) : JsonWriter{job.json}, j(job),
        scratch(job.code + job.size, scratch_size(job.command)) {}

    Text name(u64 p) {
        if (!p) return {};
        auto& entry = names[((p >> 4) ^ (p >> 15)) & 1023];
        if (entry.p != p) {
            auto s = string_at(p + 0x20, true);
            entry = {p, key_chars(s) ? s : Text{}};
        }
        return entry.value;
    }
    Text def(u64 p, u32 off) { return name(ptr(p, off)); }
    void keys(Text k, u64 p, u32 off, bool sort = false) {
        arr(k);
        keys_tmp.clear();
        for (auto r : rows(p, off, 8)) {
            auto value = name(ptr(r));
            if (value.empty()) continue;
            if (sort) keys_tmp.push_back(value);
            else str({}, value);
        }
        if (sort) {
            std::sort(keys_tmp.begin(), keys_tmp.end());
            for (auto value : keys_tmp) str({}, value);
        }
        end_arr();
    }
    void amounts(Text k, u64 table) {
        obj(k);
        auto data = rows(table, 0, 8);
        for (u32 i = 0; i < data.count && i < resources.size(); ++i) {
            i64 value = raw(data.data, 8 * i);
            if (value && !resources[i].empty()) fixed(resources[i], value);
        }
        end_obj();
    }
    void load_resources() {
        if (resources.empty()) {
            auto defs = rows(global(0x3357ad8), 0x58, 8);
            resources.reserve(defs.count);
            for (auto p : defs) resources.push_back(name(ptr(p)));
        }
    }
    void economy(u64 country) {
        load_resources();
        amounts("stock", ptr(ptr(country, 0x2f40), 0x28));
        budget("net_monthly", country + 0x2188);
        budget("income_monthly", country + 0x2118);
        budget("expenses_monthly", country + 0x2150);
    }
    void budget(Text key, u64 column) {
        totals.assign(resources.size(), {});
        indices.clear();
        auto add = [&](u64 table) {
            auto data = rows(table, 0, 8);
            for (u32 i = 0; i < data.count && i < resources.size(); ++i) {
                i64 value = raw(data.data, i * 8);
                if (!value || resources[i].empty()) continue;
                auto& b = totals[i];
                if (!b.seen) indices.push_back(i);
                b.seen = true;
                if (__builtin_add_overflow(b.total, value, &b.total)) throw Limit;
            }
        };
        add(ptr(column));
        for (auto r : rows(column, 0x28, 0x20)) add(ptr(r));
        obj(key);
        for (auto i : indices) fixed(resources[i], totals[i].total);
        end_obj();
    }
    void government(u64 p, bool fair) {
        auto g = ptr(p, 0x1db0);
        str(fair ? "government_type" : "type", def(g, 0x10));
        str("authority", def(g, 0x18));
        str("origin", def(g, 0x50));
        keys("civics", g, 0x28);
        keys("ethics", p, 0x1a30);
    }
    void capacity_value(Text key, i64 value) {
        if (value % scale) fixed(key, value);
        else number(key, value / scale);
    }
    void capacity(u64 p) {
        fixed("empire_size", i64(num(p, 0x3440)) * scale);
        capacity_value("starbase_capacity_used", raw(p, 0x38b8));
    }
    void strengths(u64 p) {
        fixed("military_power", power(p, 0x33f8));
        fixed("economy_power", power(p, 0x3418));
        fixed("tech_power", power(p, 0x3410));
        fixed("used_naval_capacity", raw(p, 0x3428));
        fixed("fleet_size", raw(p, 0x3420));
    }
    void government_details(u64 g) {
        // AB67F7: candidates only, independent of notification visibility.
        tmp.clear();
        for (auto r : rows(game, 0x288, 8)) {
            auto item = ptr(r);
            if (num(item, 0x9e8) == 6) tmp.push_back(id(item, 0xd4));
        }
        sorted(tmp);
        collect(indices, c, 0x2b50);
        arr("trait_alert_candidates");
        for (auto lid : indices)
            if (!has(tmp, lid) && has_trait_choice(get(Leader, lid))) number({}, lid);
        end_arr();
        number("council_civic_slots", num(g, 0xa4));
        number("council_unlocked_slots", num(g, 0x88));
        ids("council_position_ids", g, 0x40);
        flag("autopick_leader_traits", id(c, 0x2f30) & (1 << 6));
        auto modifier = [&](u64 type) -> u64 {
            if (type) for (auto r : rows(c, 0x1eb0, 0x28))
                if (ptr(r, 8) == type) return r;
            return 0;
        };
        arr("council_agenda_cooldown");
        for (auto r : rows(g, 0x78, 0x10)) {
            auto agenda = ptr(r, 8);
            auto k = name(agenda);
            if (k.empty()) continue;
            obj();
            str("key", k);
            number("date", num(r, 0));
            if (auto m = modifier(ptr(agenda, 0x200))) number("modifier_days", num(m, 0x10));
            else str("modifier_days", {});
            end_obj();
        }
        end_arr();
        auto relic = def(c, 0x3558);
        str("last_activated_relic", relic);
        auto cooldown = modifier(ptr(global(0x3357ae8), 0x3c8));
        number("relic_cooldown_days", relic.empty() ? 0 : num(cooldown, 0x10));
        arr("astral_actions");
        u32 index = 0;
        for (auto r : rows(c, 0x35d8, 0x40)) {
            obj();
            number("index", index++);
            flag("unlocked", byte(r, 0));
            flag("is_waiting_for_cooldown_to_start", byte(r, 1));
            number("usages", num(r, 4));
            number("next_usable_date", num(r, 8));
            end_obj();
        }
        end_arr();
    }
    void empire(u64 p, bool details = false) {
        obj("empire");
        government(p, false);
        ref("federation_id", id(p, 0x20b8));
        auto g = ptr(p, 0x1db0);
        str("council_agenda", def(g, 0x60));
        fixed("council_agenda_progress", raw(g, 0x68));
        if (details) government_details(g);
        ref("ruler_id", id(p, 0x1fb0));
        date("next_election", num(p, 0x1dbc));
        capacity(p);
        strengths(p);
        capacity_value("starbase_capacity", raw(p, 0x38c0));
        number("num_pops", num(p, 0x344c));
        end_obj();
    }
    void origin(u64 p) {
        ref("capital_colony_id", id(p, 0x19d8));
        ref("home_system_id", id(p, 0x20c4));
        ref("founder_species_id", id(p, 0x19f4));
    }
    void colony_count(u64 p) {
        u32 n = 0;
        each_id(p, 0x2b80, [&](u32) { ++n; });
        number("colony_count", n);
    }
    void fleet_count(u64 p) {
        u32 n = 0;
        for (auto r : rows(p, 0x3178, 32)) n += id(r, 8) != empty;
        number("fleet_count", n);
        number("known_tech_count", num(p, 0x1acc));
    }
    void countries() {
        all(Country, [&](u32 cid, u64 p) {
            if (!ptr(p, 0x2f28)) return;
            obj();
            number("country_id", cid);
            flag("is_player", cid == player);
            text("name", string_at(p + 0x18c0));
            str("country_type", def(p, 0x2f28));
            origin(p);
            colony_count(p);
            fleet_count(p);
            empire(p);
            economy(p);
            end_obj();
        });
    }
    Text relative(u64 p, u32 off) {
        double ratio = (double(power(p, off)) / scale) / std::max(1., double(power(c, off)) / scale);
        if (ratio < .4) return "pathetic";
        if (ratio < .67) return "inferior";
        if (ratio <= 1.5) return "equivalent";
        return ratio <= 2.5 ? "superior" : "overwhelming";
    }
    // Raw relations and the diplomacy UI have different visibility rules.
    void relations(bool fair) {
        constexpr Text flags[] = {"hostile", "neutral", "friendly", "communications",
            "open_borders", "defensive_pact", "alliance", "subject", "guarantee",
            "support_independence", "non_aggression_pact", "commercial_pact",
            "research_agreement", "migration_access", "rival", "closed_borders", "contact"};
        for (auto entry : rows(c, 0x3058, 8)) {
            u64 r = ptr(entry);
            u32 cid = id(r, 12);
            if (cid == empty) continue;
            u32 bits = id(r, 0x120);
            auto on = [&](u32 bit) { return bool(bits & (1u << bit)); };
            u64 p = fair && (on(16) || on(3)) ? get(Country, cid) : 0;
            if (fair && !p) continue;
            i64 intel = 0;
            for (auto row : rows(c, 0x3120, 0x70))
                if (id(row) == cid) intel = raw(row, 0x10);
            obj();
            number("country_id", cid);
            fixed("intel", intel);
            fixed("trust", raw(r, 0x118));
            fixed("threat", raw(r, 0x110));
            flag("in_truce", id(r, 0x30) != empty);
            if (!fair) {
                for (u32 i = 0; i < std::size(flags); ++i) flag(flags[i], on(i));
                flag("embassy", on(18));
                flag("secret_fealty", on(21));
                flag("ideological_rival", on(28));
            } else {
                text("name", string_at(p + 0x18c0));
                str("country_type", def(p, 0x2f28));
                for (int i : {16,3,15,0,2,14}) flag(flags[i], on(i));
                arr("pacts");
                for (int i = 5; i <= 13; ++i) if (on(i)) str({}, flags[i]);
                if (on(18)) str({}, "embassy");
                if (on(21)) str({}, "secret_fealty");
                end_arr();
                if (on(3) || intel >= 10 * scale) {
                    government(p, true);
                    obj("relative_power");
                    str("military", relative(p, 0x33f8));
                    str("economy", relative(p, 0x3418));
                    str("tech", relative(p, 0x3410));
                    end_obj();
                    u32 home = id(p, 0x20c4);
                    if (intel >= 10 * scale || has(systems, home)) ref("home_system_id", home);
                }
                if (intel >= 30 * scale) { colony_count(p); capacity(p); }
                if (intel >= 50 * scale) strengths(p);
                if (intel >= 70 * scale) { fleet_count(p); ids("colony_ids", p, 0x2b80); }
            }
            end_obj();
        }
    }


    u64 research_head(int i) {
        return research_count(c, i) > 0 ? ptr(c, 0x1aa0 + 24 * i + 0x50) : 0;
    }
    static u32 deck_offset(int i) { return 0x1aa0 + 24 * i + 0x110; }
    void research() {
        u64 sentinel = global(0x3358040);
        obj("research");
        for (int i = 0; i < 3; ++i) {
            u64 head = research_head(i);
            u64 tech = ptr(head, 0x18);
            Text active = tech == sentinel ? Text{} : name(tech);
            obj(areas[i]);
            str("active", active);
            ref("project", active.empty() ? id(head, 0x20) : empty);
            keys("deck", c, deck_offset(i));
            flag("auto", byte(c, 0x1aa8) & (1 << i));
            fixed("progress", raw(head, 0x10));
            fixed("stored_research", raw(c, 0x1aa0 + 0x90 + 8 * i));
            end_obj();
        }
        end_obj();
        number("known_tech_count", num(c, 0x1acc));
        // The save writer at 8F9FB1 emits (technology, points) pairs separately
        // from active queues and the three area-wide research pools.
        obj("tech_progress");
        for (auto r : rows(c, 0x1aa0 + 0xb0, 0x10)) {
            auto tech = def(r, 0);
            if (!tech.empty()) fixed(tech, raw(r, 8));
        }
        end_obj();
        obj("completed_techs");
        for (auto r : rows(c, 0x1aa0 + 0x20, 0x28)) {
            auto tech = def(r, 0x10);
            if (!tech.empty()) number(tech, num(r, 8));
        }
        end_obj();
        obj("policies");
        for (auto r : rows(c, 0x2038, 32)) {
            Text k = def(r, 8), v = def(r, 16);
            if (!k.empty() && !v.empty()) str(k, v);
        }
        end_obj();
        keys("traditions", c, 0x34d0, true);
        keys("tradition_categories", c, 0x34b8, true);
        keys("ascension_perks", c, 0x34e8, true);
    }
    void domestic() {
        obj("policy_cooldowns");
        auto years = num(base, 0x335abcc);
        for (auto r : rows(c, 0x2038, 0x20)) {
            auto k = def(r, 8);
            int last = num(r, 0x18);
            if (!k.empty()) number(k, last ? last + i64(years) * 0x21c0 : 0);
        }
        end_obj();
        keys("relics", c, 0x3500);
        for (bool details : {false, true}) {
            arr(details ? "edict_details" : "edicts");
            for (auto r : rows(c, 0x2cb8, 0x20)) {
                auto k = def(r, 0x10);
                if (k.empty()) continue;
                if (!details) { str({}, k); continue; }
                obj();
                str("key", k);
                number("start_date", num(r, 0xc));
                number("expiry_date", num(r, 8));
                flag("perpetual", byte(r, 0x18));
                end_obj();
            }
            end_arr();
        }
    }
    template<class F> void incoming(F emit) {
        for (auto r : rows(c, 0x1dd0, 0x10)) {
            auto a = ptr(r, 8);
            if (id(a, 0x24) == player && num(a, 0x28) == 1) emit(a);
        }
    }
    void war_records() {
        // 817C40 -> 76C050, BC9700. Only the standard module owns this vector.
        arr("casus_belli");
        auto module = ptr(c, 0x2f50);
        if (ptr(module) == base + 0x25835d0) {
            for (auto r : rows(module, 0x70, 0x20)) {
                if (id(r, 0x10) != player) continue;
                obj();
                str("type", def(r, 8));
                ref("target_id", id(r, 0x14));
                end_obj();
            }
        }
        end_arr();
        // Offers are stored in the recipient's inbox. Match both endpoints and war.
        arr("peace_offers");
        player_wars([&](u32 wid, u64 w) {
            constexpr Text terms[] = {"status_quo", "surrender", "demand_surrender"};
            for (auto off : {0x88, 0xa0}) {
                auto target = id(rows(w, off, 0x18).data, 8);
                for (auto row : rows(get(Country, target), 0x1dd0, 0x10)) {
                    auto a = ptr(row, 8);
                    if (id(a, 0x24) != target || num(a, 0x28) != 1 ||
                        (target != player && id(a, 0x20) != player) ||
                        id(ptr(a, 0x40), 0x88) != 0x2d80 || id(a, 0x60) != wid) continue;
                    auto term = id(a, 0x64);
                    obj();
                    number("proposal_id", ptr(a, 0x30));
                    number("actor_id", id(a, 0x20));
                    number("target_id", target);
                    number("war_id", wid);
                    str("peace", term < std::size(terms) ? terms[term] : Text{});
                    date("timeout", num(a, 0x38));
                    end_obj();
                }
            }
        });
        end_arr();
    }
    // 4.6.2 701CA0 / 6FB850. Keep partial resource data for inspection,
    // but flag any extra or unreadable terms for the proposal adapter.
    void trade(u64 a) {
        if (ptr(a) != base + 0x25aa7d0) return str("trade", {});
        obj("trade");
        auto leg = [&](Text key, u64 p) {
            obj(key);
            ref("from_id", id(p, 8));
            ref("to_id", id(p, 12));
            // 6FB944 serializes the resource reservation flag (token 2E7C).
            auto reserve = byte(p, 0x106);
            flag("reserve", reserve == 1);
            auto read = [&](Text kind, u64 table) {
                auto data = rows(table, 0, 8);
                bool complete = data.count != 0;
                obj(kind);
                for (u32 i = 0; i < data.count; ++i) {
                    auto value = raw(data.data, 8*i);
                    if (!value) continue;
                    if (i < resources.size() && !resources[i].empty()) fixed(resources[i], value);
                    else complete = false;
                }
                end_obj();
                return complete;
            };
            bool once = read("resources", ptr(p, 0xc0));
            bool monthly = read("monthly_resources", ptr(p, 0xe0));
            arr("unsupported");
            if (num(p, 0x24)) str({}, "system");
            if (num(p, 0x3c)) str({}, "leaders");
            if (num(p, 0x54)) str({}, "fleets");
            if (num(p, 0x6c)) str({}, "nested");
            if (num(p, 0x84)) str({}, "join_war");
            if (num(p, 0x9c)) str({}, "leave_war");
            if (num(p, 0xb4)) str({}, "nested_extra");
            if (ptr(p, 0xb8) & 0xffffffffffffULL) str({}, "flags");
            if (byte(p, 0x104)) str({}, "sensor_charts");
            if (byte(p, 0x105)) str({}, "sensor_link");
            if (reserve > 1 || num(p, 0x108) || ptr(p, 0x110)) str({}, "other");
            if (!once) str({}, "resources");
            if (!monthly) str({}, "monthly_resources");
            end_arr();
            end_obj();
        };
        leg("offer", a + 0x68);
        leg("request", a + 0x180);
        number("years", num(a, 0x299));
        ref("trade_id", id(a, 0x2a8));
        flag("unsupported", byte(a, 0x298));
        end_obj();
    }
    void diplomatic_replies() {
        // 2E3CFC / 3BCBD6 / A510DA: only the player's own response messages.
        std::vector<u64> endings;
        arr("diplomatic_replies");
        for (auto slot : rows(game, 0x288, 8)) {
            auto m = ptr(slot);
            if (id(m, 0x10) != player || ptr(m, 0xbf0)) continue;
            auto a = ptr(m, 0x398);
            auto stamp = num(m, 0xb8), until = num(m, 0xb4);
            if (stamp <= 0 || stamp > now || (until > 0 && until <= now)) continue;
            if (def(m, 0x18) == "DIPLO_ACTION_OFFER_PEACE" &&
                string_at(m + 0x30).starts_with("WAR_END_")) endings.push_back(m);
            if (!a) continue;
            auto target = id(a, 0x24), reply = id(a, 0x28);
            if (id(a, 0x20) != player || target == empty || target == player ||
                (reply != 2 && reply != 3)) continue;
            auto token = id(ptr(a, 0x40), 0x88);
            if (token == 0x2d80) {
                if (def(m, 0x18) != "DIPLO_ACTION_OFFER_PEACE" || ptr(a) != base + 0x25aab20) continue;
            } else if (token != 0x3081 || def(m, 0x18) != "DIPLO_ACTION_OFFER_TRADE_DEAL") continue;
            obj();
            str("action_key", action_key(token));
            number("proposal_id", ptr(a, 0x30));
            number("actor", player);
            number("recipient", target);
            date("date", stamp);
            str("reply", reply == 3 ? "accept" : "decline");
            if (token == 0x2d80) {
                constexpr Text terms[] = {"status_quo", "surrender", "demand_surrender"};
                auto term = id(a, 0x64);
                ref("war_id", id(a, 0x60));
                str("peace", term < std::size(terms) ? terms[term] : Text{});
            }
            end_obj();
        }
        end_arr();
        // 3BC65A localization, 3BCB7C notification ID. No proposal or war
        // handle in this message. Never assign it to a particular proposal.
        arr("war_end_notifications");
        for (auto m : endings) {
            obj();
            text("localization", string_at(m + 0x30));
            date("date", num(m, 0xb8));
            ref("notification_id", id(m, 0xb0));
            end_obj();
        }
        end_arr();
    }
    void proposals() {
        arr("outgoing_proposals");
        std::vector<u64> seen;
        auto outgoing = [&](u64 proposal, u32 target) {
            if (id(proposal, 0x20) != player || num(proposal, 0x28) != 1) return;
            auto token = id(ptr(proposal, 0x40), 0x88);
            if (target != empty && (id(proposal, 0x24) != target || token != 0x3081)) return;
            auto pid = ptr(proposal, 0x30);
            if (token == 0x3081) {
                if (std::find(seen.begin(), seen.end(), pid) != seen.end()) return;
                seen.push_back(pid);
            }
            obj();
            number("proposal_id", pid);
            str("action_key", action_key(token));
            number("target_id", id(proposal, 0x24));
            if (token == 0x3081) {
                number("proposer_id", player);
                ref("recipient_id", id(proposal, 0x24));
                number("expiry_date", num(proposal, 0x38));
                trade(proposal);
            }
            end_obj();
        };
        for (auto row : rows(c, 0x1dd0, 0x10)) outgoing(ptr(row, 8), empty);
        for (auto r : rows(c, 0x3058, 8)) {
            auto rel = ptr(r);
            auto target = id(rel, 12);
            if (!rel || !(id(rel, 0x120) & 8) || target == player || target == empty) continue;
            for (auto row : rows(get(Country, target), 0x1dd0, 0x10))
                outgoing(ptr(row, 8), target);
        }
        end_arr();
        arr("pending_proposals");
        seen.clear();
        incoming([&](u64 a) {
            auto action = ptr(a, 0x40);
            auto token = id(action, 0x88);
            if (token == 0x3081) {
                auto pid = ptr(a, 0x30);
                if (std::find(seen.begin(), seen.end(), pid) != seen.end()) return;
                seen.push_back(pid);
            }
            obj();
            number("proposal_id", ptr(a, 0x30));
            str("action_key", action_key(token));
            if (action) number("action_token", token);
            else str("action_token", {});
            number("proposer_id", id(a, 0x20));
            number("recipient_id", player);
            number("target_id", id(a, 0x20)); // Counterparty for native_actions.
            number("expiry_date", num(a, 0x38));
            flag("waiting_for_vote", byte(a, 0x48));
            str("status", "propose");
            if (token == 0x3081) trade(a);
            end_obj();
        });
        end_arr();
    }
    void events() {
        for (bool saved : {false, true}) {
            if (saved) obj("open_events_save");
            else arr("events");
            for (auto row : rows(game, 0x180, 8)) {
                u64 r = ptr(row);
                if (id(r, 0x184) != player) continue;
                u64 definition = ptr(ptr(r, 8));
                u32 event = id(r, 0x180);
                Text k = name(definition);
                if (k.empty() || event == empty) continue;
                if (saved) index(event);
                obj();
                str("key", k);
                if (saved) date("record_date", num(r, 0x188));
                else {
                    number("event_id", event);
                    number("expiry", num(r, 0x188));
                    obj("root");
                    number("type", raw(r, 0x18));
                    number("id", id(r, 0x20));
                    end_obj();
                    // 429CB0: a missing linked scope points back to itself.
                    for (u32 off : {0x30, 0x38, 0x40}) {
                        auto link = ptr(r, 0x10 + off);
                        if (!link || link == r + 0x10) continue;
                        obj(off == 0x30 ? "scope_root" : off == 0x38 ? "from" : "prev");
                        number("type", raw(link, 8));
                        number("id", id(link, 0x10));
                        end_obj();
                    }
                    arr("options");
                    u32 i = 0;
                    for (auto button : rows(definition, 0x628, 16)) {
                        if (auto option = ptr(button)) {
                            obj();
                            number("index", i);
                            str("key", name(option + 0x110));
                            str("available", {});
                            end_obj();
                        }
                        ++i;
                    }
                    end_arr();
                }
                end_obj();
            }
            if (saved) end_obj();
            else end_arr();
        }
    }
    Text token(u32 n) {
        auto t = base + 0x384aa30;
        if (num(t, 12) <= 0 || n >= id(t, 12) || !ptr(t)) return {};
        return name(ptr(t) + u64(n) * 0x30 - 0x10);
    }
    void buildable(u64 p) {
        u64 code = ptr(ptr(p), 0x80);
        Text kind;
        if (code && byte(code, 0) == 0xb8 && byte(code, 5) == 0xc3) {
            auto k = token(id(code, 1));
            if (k.starts_with("buildable_")) kind = k.substr(10);
        }
        str("kind", kind.empty() ? "unknown" : kind);
        auto optional_id = [&](Text k, u32 off) {
            if (id(p, off) != empty) number(k, id(p, off));
        };
        auto definition = [&](Text k) {
            if (auto s = def(p, 8); !s.empty()) str(k, s);
        };
        if (kind == "district" || kind == "replace_district") definition("district");
        else if (kind == "zone") { definition("zone"); optional_id("district", 0x14); }
        else if (kind.starts_with("planet_") && kind.ends_with("_building")) {
            optional_id("zone", 0x14);
            if (kind.find("_repair_") != Text::npos) optional_id("building", 0x18);
            else definition("building");
        } else if (kind == "clear_deposit_blocker") optional_id("deposit", 8);
        else if (kind == "army") {
            definition("army");
            optional_id("species", 0x10);
            optional_id("colony", 0x18);
            optional_id("starbase", 0x20);
        } else if (kind == "starbase_building" || kind == "starbase_module" ||
                   kind == "starbase_upgrade") {
            optional_id("starbase", 0x10);
            if (kind == "starbase_upgrade") definition("level");
            else {
                definition(kind == "starbase_module" ? "module" : "building");
                optional_id("slot", 0x14);
            }
        } else if (kind == "ship" || kind == "colony_ship" || kind == "ship_reinforcement" ||
                   kind == "defense_platform" || kind == "starbase_upgrade_design") {
            optional_id("design", 0x538);
            optional_id("starbase", 0x540);
            if (kind == "colony_ship") optional_id("species", 0x570);
            if (kind == "ship_reinforcement") optional_id("template", 0x560);
        } else if (kind == "defense_platform_upgrade") optional_id("starbase", 12);
    }
    void queue(Text k, u32 qid) {
        arr(k);
        each_id(get(Queue, qid), 0x20, [&](u32 iid) {
            auto item = get(Item, iid);
            if (!item) return;
            obj();
            number("id", iid);
            buildable(ptr(item, 0x18));
            fixed("progress", raw(item, 0x28));
            fixed("days", raw(item, 0x30));
            amounts("cost", ptr(item, 0x38));
            end_obj();
        });
        end_arr();
    }
    void districts(u64 colony) {
        obj("districts");
        each_id(colony, 0x88, [&](u32 did) {
            auto d = get(District, did);
            if (auto type = def(d, 0x20); !type.empty()) number(type, num(d, 0x1c8));
        });
        end_obj();
        tmp.clear();
        arr("district_details");
        each_id(colony, 0x88, [&](u32 did) {
            auto d = get(District, did);
            if (!d) return;
            obj();
            number("district_id", did);
            str("type", def(d, 0x20));
            number("level", num(d, 0x1c8));
            arr("zone_slots");
            each_id(d, 0x30, [&](u32 slot_id) {
                auto s = get(Slot, slot_id);
                if (!s) return;
                u32 zid = id(s, 0x20);
                obj();
                number("zone_slot_id", slot_id);
                str("slot_type", def(s, 0x18));
                ref("zone_id", zid);
                end_obj();
                if (zid != empty) tmp.push_back(zid);
            });
            end_arr();
            end_obj();
        });
        end_arr();
        for (bool details : {false, true}) {
            obj(details ? "zone_buildings" : "zones");
            for (auto zid : tmp) {
                auto z = get(Zone, zid);
                if (!z) continue;
                index(zid);
                if (!details) { obj(); str("zone", def(z, 0x20)); }
                arr(details ? "" : "buildings");
                each_id(z, 0x1a8, [&](u32 bid) {
                    auto b = get(Building, bid);
                    if (!b) return;
                    Text type = def(b, 0x20);
                    if (details) {
                        obj();
                        number("building_id", bid);
                        str("type", type);
                        flag("disabled", byte(b, 0x1a8) & 2);
                        flag("ruined", byte(b, 0x1a8) & 1);
                        end_obj();
                    } else if (!type.empty()) str({}, type);
                });
                end_arr();
                if (!details) end_obj();
            }
            end_obj();
        }
    }
    static bool blocker(u64 type) { return byte(ptr(type, 0x9b8), 0x81) != 0; }
    void colonies() {
        arr("colonies");
        each_id(c, 0x2b80, [&](u32 cid) {
            auto colony = get(Colony, cid);
            if (!colony || byte(colony, 0x10fc)) return;
            u32 pid = id(colony, 0x10f8);
            auto planet = get(Planet, pid);
            if (id(planet, 0xe0) != cid) return;
            auto q = id(planet, 0xe4), a = id(colony, 0xc0);
            obj();
            number("colony_id", cid);
            number("planet_id", pid);
            ref("system_id", id(planet, 0x50));
            ref("queue_id", q);
            ref("army_queue_id", a);
            queue("queue_items", q);
            queue("army_queue_items", a);
            str("designation", def(colony, 0x100));
            // ECD820 colony writer, DE9720 carrier writer (+0xd8).
            str("manual_designation", def(colony, 0x108));
            date("manual_designation_changed_date", num(colony, 0x114));
            ref("governor_id", id(colony, 0xfc));
            number("ascension_tier", num(colony, 0x110));
            ref("colonizing_species_id", id(colony, 0x48));
            date("colonize_date", num(planet, 0x188));
            ref("original_owner_id", id(planet, 0xe8));
            ids("species", colony, 0x10b8);
            ids("enslaved_species", colony, 0x10d0);
            flag("automation", byte(colony, 0x10a8));
            flag("deploy_in_orbit", id(planet, 0xe1c) & 0x40);
            flag("army_builder_flag", id(colony, 0x1210) & 8);
            number("planet_size", num(planet, 0x150));
            str("planet_class", def(planet, 0x148));
            ref("owner_id", id(planet, 0xd0));
            ref("controller_id", id(planet, 0x540));
            fixed("devastation", raw(planet, 0x938));
            number("num_pops", num(colony, 0x1150));
            number("num_sapient_pops", num(colony, 0x1148));
            number("num_potential_followers", num(colony, 0x114c));
            number("unemployed_pops", num(colony, 0x1154));
            number("civilians", num(colony, 0x1158));
            amounts("produces_monthly", ptr(colony, 0x1000));
            amounts("upkeep_monthly", ptr(colony, 0x1020));
            amounts("balance_monthly", ptr(colony, 0x1040));
            // ECDD8C: occupied slots contain (stratum, preferred job) pointers.
            arr("favorite_jobs");
            auto slots = ptr(colony, 0x1068);
            int remaining = num(colony, 0x1070);
            auto limit = num(colony, 0x1074) + byte(colony, 0x1078);
            for (int i = 0; slots && remaining > 0 && i <= limit; ++i) {
                auto slot = slots + i * 24;
                if (!byte(slot, 4)) continue;
                str({}, def(slot, 0x10));
                --remaining;
            }
            end_arr();
            i64 jobs = 0;
            Ids civilians{&scratch}, unemployed{&scratch};
            // Mixed colonies need the population affected by a template. A
            // group's presence in one role does not assign its full size there.
            bool mixed = rows(colony, 0x10b8, 4).count > 1;
            std::pmr::unordered_map<u32, u32> owners{&scratch};
            if (mixed) {
                std::pmr::unordered_map<u32, i64> counts{&scratch};
                i64 total = 0;
                each_id(colony, 0x20, [&](u32 gid) {
                    auto group = get(PopGroup, gid);
                    if (!group || id(group, 0x1a8) != cid) return;
                    auto sid = id(group, 0x198);
                    if (sid == empty || !contains_id(colony, 0x10b8, sid)) return;
                    owners[gid] = sid;
                    auto n = num(group, 0x3d0);
                    counts[sid] += n;
                    total += n;
                });
                if (total == num(colony, 0x1150)) {
                    obj("species_pops");
                    each_id(colony, 0x10b8, [&](u32 sid) {
                        index(sid);
                        number({}, counts[sid]);
                    });
                    end_obj();
                } else {
                    owners.clear();
                }
            }
            arr("jobs");
            each_id(colony, 0x38, [&](u32 jid) {
                auto job = get(PopJob, jid);
                if (!job) return;
                obj();
                number("job_id", jid);
                str("type", def(job, 0x18));
                fixed("workforce", raw(job, 0xf8));
                fixed("max_workforce", raw(job, 0x100));
                fixed("workforce_limit", raw(job, 0x110));
                fixed("automated_workforce", raw(job, 0xf0));
                fixed("bonus_workforce", raw(job, 0x108));
                fixed("automated_workforce_limit", raw(job, 0x118));
                fixed("max_automated_workforce", raw(job, 0x120));
                auto groups = rows(job, 0x148, 8);
                if (mixed && groups.count) {
                    u32 sid = empty;
                    for (auto row : groups) {
                        auto member = owners.find(id(row));
                        if (member == owners.end() || (sid != empty && sid != member->second)) {
                            sid = empty;
                            break;
                        }
                        sid = member->second;
                    }
                    if (sid != empty) number("species_id", sid);
                }
                end_obj();
                if (raw(job, 0x100) > 0) jobs += raw(job, 0x110) - raw(job, 0xf8);
                // EEA434 -> B14900/B14AB0 and EEA521: job contributions are
                // (group ref, amount) pairs. A group can occur more than once.
                if (!groups.count) return;
                auto category = ptr(ptr(job, 0x18), 0xb80);
                if (byte(category, 0x9d9)) {
                    for (auto row : groups) civilians.push_back(id(row));
                }
                if (byte(category, 0x9da)) {
                    for (auto row : groups) unemployed.push_back(id(row));
                }
            });
            end_arr();
            sorted(civilians);
            sorted(unemployed);
            arr("pop_groups");
            each_id(colony, 0x20, [&](u32 gid) {
                bool civilian = has(civilians, gid), idle = has(unemployed, gid);
                if (!civilian && !idle) return;
                auto group = get(PopGroup, gid);
                if (id(group, 0x1a8) != cid) return;
                civilian = civilian && !(byte(group, 0x188) & 1);
                if (!civilian && !idle) return;
                obj();
                number("pop_id", gid);
                number("size", num(group, 0x3d0));
                ref("species_id", id(group, 0x198));
                flag("civilian", civilian);
                flag("unemployed", idle);
                end_obj();
            });
            end_arr();
            fixed("free_jobs", std::max<i64>(0, jobs));
            fixed("total_housing", raw(colony, 0x1108));
            fixed("housing_usage", raw(colony, 0x1110));
            fixed("free_housing", raw(colony, 0x1118));
            fixed("amenities", raw(colony, 0x1128));
            fixed("amenities_usage", raw(colony, 0x1130));
            fixed("free_amenities", raw(colony, 0x1120));
            fixed("stability", raw(colony, 0x1138));
            fixed("crime", raw(colony, 0x1140));
            arr("deposits");
            each_id(planet, 0x60, [&](u32 did) {
                if (auto d = get(Deposit, did)) {
                    obj();
                    number("deposit_id", did);
                    str("type", def(d, 0x18));
                    flag("is_blocker", blocker(ptr(d, 0x18)));
                    end_obj();
                }
            });
            end_arr();
            districts(colony);
            end_obj();
        });
        end_arr();
    }


    Text design(u32 did) { return name(ship_size(did)); }
    void stage_details(u64 stage) {
        str("ship_size", def(stage, 8));
        arr("sections");
        for (auto row : rows(stage, 0x18, 8)) {
            auto section = ptr(row);
            if (!section) continue;
            obj();
            text("slot", string_at(section + 0x18));
            str("template", def(section, 0x40));
            arr("components");
            for (auto part : rows(section, 0x50, 0x20)) {
                auto slot = ptr(part, 8);
                obj();
                text("slot", slot ? string_at(slot + 0x18) : Text{});
                str("template", def(part, 0x10));
                end_obj();
            }
            end_arr();
            end_obj();
        }
        end_arr();
        keys("required_components", stage, 0x30);
    }
    void order_target(u64 order) {
        auto token = id(order, 0x18);
        auto vt = ptr(order);
        auto matches = [&](u32 t, u32 rva) { return token == t && vt == base + rva; };
        if (matches(0x2d0d, 0x25b0d30)) {
            obj("order_target");
            ref("system_id", id(order, 0x50));
            fixed("x", raw(order, 0x38));
            fixed("y", raw(order, 0x40));
        } else if (matches(0x2d0e, 0x25c4420) && byte(order, 0x2c) == 1) {
            obj("order_target");
            ref("planet_id", id(order, 0x28));
        } else if (matches(0x3052, 0x25c6520) || matches(0x32c9, 0x25c1c00)) {
            obj("order_target");
            flag("exclude_allied", byte(order, 0x28));
            flag("home_base", byte(order, 0x29));
        } else if (matches(0x3030, 0x2588860)) {
            obj("order_target");
            ref("project_id", id(order, 0x28));
            fixed("progress", raw(order, 0x30));
        } else if (matches(0x3d79, 0x25c60f8) || matches(0x4282, 0x25c5fa0)) {
            obj("order_target");
            ref(token == 0x3d79 ? "site_id" : "rift_id", id(order, 0x28));
        } else if (matches(0x33a2, 0x25ba8a0)) {
            obj("order_target");
            ref("fleet_id", id(order, 0x2c));
        } else if (matches(0x3334, 0x25b0e88) || matches(0x350b, 0x25c7008)) {
            obj("order_target");
            ref("fleet_id", id(order, 0x28));
        } else if (matches(0x3335, 0x25b0928)) {
            obj("order_target");
            ref("planet_id", id(order, 0x30));
        } else if (matches(0x3a9c, 0x25c7198) && byte(order, 0x4c) == 2) {
            // DFBA2A resolves the queue owner to the starbase orbitable.
            obj("order_target");
            ref("starbase_id", id(order, 0x48));
        } else if (matches(0x3b07, 0x25c8118) || matches(0x3b0b, 0x25c7f80) ||
                   matches(0x3b0d, 0x25c8408)) {
            obj("order_target");
            ref("bypass_id", id(order, 0x28));
            if (token == 0x3b0b) ref("destination_bypass_id", id(order, 0x2c));
        } else if (matches(0x33a6, 0x25c6c00)) {
            obj("order_target");
            ref("colony_id", id(order, 0x28));
        } else if (matches(0x3540, 0x25c6eb0)) {
            obj("order_target");
            ref("planet_id", id(order, 0x70));
            ref("fleet_id", id(order, 0x28));
        } else if (matches(0x2d19, 0x25c6d58) || matches(0x2d15, 0x25902c0)) {
            obj("order_target");
            ref("planet_id", id(order, 0x28));
            fixed("progress", raw(order, token == 0x2d19 ? 0x30 : 0x88));
        } else if (matches(0x2ee2, 0x25c6aa8) || matches(0x2d0f, 0x25c6950)) {
            obj("order_target");
            number("holder_type", num(order, 0x30));
            ref("holder_id", id(order, 0x34));
            fixed("progress", raw(order, token == 0x2ee2 ? 0x38 : 0x580));
        } else if (matches(0x42f2, 0x25c86f8)) {
            obj("order_target");
            ref("system_id", id(order, 0x34));
            ref("fleet_id", id(order, 0x28));
        } else return str("order_target", {});
        end_obj();
    }
    void fleet_queue(u64 fleet) {
        // D78F10 iterates pointers. D7C7A3 serializes token and payload in order.
        auto count = num(fleet, 0x2e4);
        auto entries = rows(fleet, 0x2d8, 8);
        flag("queued", count > 0);
        number("queued_count", count);
        arr("queued_orders");
        int emitted = 0;
        for (auto entry : entries) {
            if (emitted == 64) break;
            auto order = ptr(entry);
            if (!order || order == global(0x3358200)) break;
            obj();
            str("order", token(id(order, 0x18)));
            ref("order_id", id(order, 0x12));
            order_target(order);
            end_obj();
            ++emitted;
        }
        end_arr();
        flag("queue_truncated", count != emitted);
    }
    void durability(u64 f) {
        constexpr Text fields[] = {"hull", "shield", "armor", "max_hull", "max_shield", "max_armor"};
        constexpr u32 offsets[] = {0xb00, 0xb08, 0xb10, 0xfb8, 0xfc0, 0xfc8};
        i64 values[std::size(fields)]{};
        each_id(f, 0x320, [&](u32 sid) {
            if (auto ship = get(Ship, sid))
                for (size_t i = 0; i < std::size(fields); ++i) values[i] += raw(ship, offsets[i]);
        });
        for (size_t i = 0; i < std::size(fields); ++i) fixed(fields[i], values[i]);
    }
    static Text fleet_kind(Text s) {
        if (s.empty()) return "other";
        if (s == "science") return "science_ship";
        if (s == "constructor" || s == "colonizer" || s == "transport") return s;
        if (s.starts_with("starbase_")) return "starbase";
        if (s.ends_with("_station") || s.starts_with("military_station")) return "station";
        return "military";
    }
    void movement(u64 f, bool own, bool colonizer) {
        auto path = rows(f, 0x610, 0x30);
        flag("path_truncated", path.count > 64);
        path.count = std::min(path.count, 64u);
        arr("path");
        for (auto node : path) {
            obj();
            ref("system_id", id(node, 0x20));
            fixed("x", raw(node, 8));
            fixed("y", raw(node, 0x10));
            number("ftl", num(node, 0x28));
            ref("bypass_id", id(node, 0x2c));
            end_obj();
        }
        end_arr();
        auto day = [](int t) { return (i64(t) - 0x29c55c0) / 24; };
        int eta = num(f, 0x620);
        bool valid = path.count && day(eta) > 1;
        date("eta_date", valid ? eta : 0);
        if (valid) number("eta_days", day(eta) - day(now));
        else str("eta_days", {});
        ref("target_system_id", id(f, 0x580));
        fixed("target_x", raw(f, 0x568));
        fixed("target_y", raw(f, 0x570));
        number("movement_state", num(f, 0x690));
        number("time_since_last_path_update", num(f, 0x5f8));
        number("ftl_windup", num(f, 0x660));
        number("ftl_total_windup", num(f, 0x664));
        number("ftl_winddown", num(f, 0x668));
        number("ftl_anim_counter", num(f, 0x66c));
        number("mia_type", num(f, 0x1078));
        date("mia_return_date", num(f, 0x107c));
        i64 slowest = 0;
        arr("ship_speed");
        each_id(f, 0x320, [&](u32 sid) {
            auto ship = get(Ship, sid);
            if (!ship) return;
            i64 speed = raw(ship, 0x1010);
            if (speed > 0 && (!slowest || speed < slowest)) slowest = speed;
            obj();
            number("ship_id", sid);
            if (own) ref("design_id", id(ship, 0xa48));
            if (own && colonizer) {
                auto pending = ptr(ship, 0xb20);
                if (!pending || ptr(pending) == base + 0x2528568) {
                    str("pending_designation", pending ? def(pending, 8) : Text{});
                    flag("pending_automation", pending && byte(pending, 0x14));
                }
            }
            fixed("speed", raw(ship, 0xad0));
            flag("jump_drive_cooldown", id(ship, 0x510) & (1 << 12));
            date("last_jump_date", num(ship, 0x104c));
            end_obj();
        });
        end_arr();
        fixed("max_speed", std::max<i64>(10000, slowest));
    }
    void fleet(u32 fid, u64 f, bool summary, bool all_fleets = false) {
        u32 first = empty, count = 0;
        each_id(f, 0x320, [&](u32 sid) { if (!count++) first = sid; });
        Text size = design(id(get(Ship, first), 0xa48)), kind = fleet_kind(size);
        if (all_fleets && kind == "station") return;
        u32 sid = id(f, 0x5a8);
        obj();
        number("fleet_id", fid);
        str("kind", kind);
        str("ship_size", size);
        ref("system_id", sid);
        flag("combat", in_combat(f));
        if (!all_fleets) movement(f, !summary && id(f, 0x448) == player, kind == "colonizer");
        if (summary) {
            i64 strength = power(f, 0x308);
            ref("owner_id", id(f, 0x448));
            number("ship_count", count);
            fixed("military_power", strength);
            // A captured starbase can remain in sensor range outside owned_fleets.
            if (!all_fleets && id(f, 0x448) != player && strength > 0 && sid != empty)
                threats.push_back(sid);
        } else {
            ids("ships", f, 0x320);
            u64 order = ptr(f, 0x2c8);
            if (order == global(0x3358200)) order = 0;
            str("order", order ? token(id(order, 0x18)) : Text{});
            ref("order_id", id(order, 0x12));
            order_target(order);
            if (ptr(order) == base + 0x2588860)
                project_orders.try_emplace(id(order, 0x28), fid, raw(order, 0x30));
            if (ptr(order) == base + 0x25c6d58 && id(order, 0x18) == 0x2d19)
                anomaly_orders.try_emplace(id(order, 0x28), fid, raw(order, 0x30));
            flag("upgrade_gate", byte(f, 0x1278) & 1);
            arr("transported_armies");
            tmp.clear();
            each_id(f, 0x320, [&](u32 ship) {
                u32 aid = id(get(Ship, ship), 0xb28);
                auto a = get(Army, aid);
                if (id(a, 0x174) != ship || id(a, 0x16c) != player || !byte(a, 0x2c1)) return;
                if (std::find(tmp.begin(), tmp.end(), aid) == tmp.end()) {
                    tmp.push_back(aid);
                    number({}, aid);
                }
            });
            end_arr();
            fixed("military_power", power(f, 0x308));
            fixed("x", raw(f, 0x590));
            fixed("y", raw(f, 0x598));
            durability(f);
            fleet_queue(f);
            u32 stance = id(f, 0x460);
            const u32 properties = id(f, 0x1268);
            str("bombardment_stance", def(f, 0x458));
            flag("friends_should_follow", properties & 0x80);
            flag("rally_troops", properties & 0x100);
            flag("force_evasive_pathfinding", properties & 0x1000);
            // D9F759 changes the cloaked bit. Bit 14 is a separate lockout.
            flag("is_cloaked", properties & 0x2000);
            const u32 ship_class = byte(f, 0x1280);
            if (!(ship_class == 10 && (properties & 0x200))) {
                number("automation_group", ship_class);
                arr("default_automation_keys");
                for (auto g : rows(c, 0x39e0, 32)) {
                    if (id(g, 0x18) != ship_class) continue;
                    for (auto k : rows(g, 8, 48)) text({}, string_at(k + 16));
                }
                end_arr();
            }
            str("stance", !stance ? "" : stance == 1 ? "aggressive" : stance == 2 ? "evasive" : "none");
            ref("template_id", id(f, 0x3d0));
        }
        end_obj();
    }
    void fleets() {
        arr("fleets");
        for (auto r : rows(c, 0x3178, 32)) {
            u32 fid = id(r, 8);
            if (fid == empty) continue;
            owned_fleets.push_back(fid);
            if (auto f = get(Fleet, fid)) fleet(fid, f, false);
        }
        end_arr();
        sorted(owned_fleets);
        collect(visible, c, 0x1f78);
        arr("visible_fleets");
        for (u32 fid : visible) {
            if (has(owned_fleets, fid)) continue;
            if (auto f = get(Fleet, fid)) fleet(fid, f, true);
        }
        end_arr();
        sorted(threats);
        arr("fleet_templates");
        each_id(c, 0x2a50, [&](u32 tid) {
            auto t = get(Template, tid);
            if (!t) return;
            obj();
            number("template_id", tid);
            ref("fleet_id", id(t, 0x88));
            ref("home_base_id", id(t, 0x70));
            number("home_base_type", byte(t, 0x74));
            number("fleet_size", raw(t, 0x90) / scale);
            arr("designs");
            for (auto d : rows(t, 0x28, 0x560)) {
                if (id(d, 0x550) == empty) continue;
                obj();
                number("design_id", id(d, 0x550));
                number("count", num(d, 0x558));
                end_obj();
            }
            end_arr();
            end_obj();
        });
        end_arr();
        obj("ship_designs");
        each_id(c, 0x1e90, [&](u32 did) {
            if (auto k = design(did); !k.empty()) { index(did); str({}, k); }
        });
        end_obj();
        obj("ship_design_details");
        each_id(c, 0x1e90, [&](u32 did) {
            auto stages = rows(get(Design, did), 0x20, 0x110);
            if (!stages.count || design(did).empty()) return;
            index(did);
            obj();
            stage_details(stages.data);
            if (stages.count > 1) {
                arr("growth_stages");
                for (auto stage : stages) { obj(); stage_details(stage); end_obj(); }
                end_arr();
            }
            end_obj();
        });
        end_obj();
    }
    void starbases() {
        all(Starbase, [&](u32 bid, u64 b) {
            auto fleet = station_fleet(b);
            if (id(fleet, 0x448) == player)
                stations.push_back({bid, empty, id(fleet, 0x30), b});
        });
        // Enumeration by slot is already sorted by low 24 bits.
        size_t left = stations.size();
        obj("claims");
        all(System, [&](u32 sid, u64 s) {
            for (auto claim : rows(s, 0x618, 0x18)) {
                if (id(claim, 8) != player) continue;
                index(sid);
                integer(num(claim, 0x10));
                break;
            }
            if (!left) return;
            each_id(s, 0x630, [&](u32 bid) {
                auto it = std::lower_bound(stations.begin(), stations.end(), bid,
                    [](const Station& a, u32 b) { return (a.bid & 0xffffff) < (b & 0xffffff); });
                if (it != stations.end() && it->bid == bid && it->sid == empty) {
                    it->sid = sid;
                    owned.push_back(sid);
                    --left;
                }
            });
        });
        end_obj();
        sorted(owned);
        arr("starbases");
        for (auto [bid, sid, fid, b] : stations) {
            obj();
            number("starbase_id", bid);
            ref("system_id", sid);
            ref("station_ship_id", id(b, 0x98));
            ref("station_fleet_id", fid);
            str("level", def(b, 0x890));
            u32 build = id(b, 0x880), yard = id(b, 0x884);
            ref("build_queue_id", build);
            ref("shipyard_queue_id", yard);
            queue("build_queue_items", build);
            queue("queue_items", yard);
            for (u32 off : {0x5e0, 0x5f8}) {
                obj(off == 0x5e0 ? "modules" : "buildings");
                u32 i = 0;
                for (auto r : rows(b, off, 8)) {
                    if (auto k = name(ptr(r)); !k.empty()) { index(i); str({}, k); }
                    ++i;
                }
                end_obj();
            }
            end_obj();
        }
        end_arr();
    }
    void orbital_deposits(u32 pid) {
        auto planet = get(Planet, pid);
        bool started = false;
        each_id(planet, 0x60, [&](u32 did) {
            auto type = ptr(get(Deposit, did), 0x18);
            if (!type || blocker(type)) return;
            if (!started) {
                obj();
                number("planet_id", pid);
                ref("orbital_station_id", id(planet, 0x560));
                arr("deposits");
                started = true;
            }
            obj();
            number("deposit_id", did);
            str("type", name(type));
            auto kind = byte(type, 0x1e0);
            key("required_station");
            out += kind == 5 ? "\"mining_station\"" : kind == 6 ? "\"research_station\"" : "\"\"";
            end_obj();
        });
        if (started) { end_arr(); end_obj(); }
    }
    void collect_surveyed() {
        for (auto r : rows(c, 0x1e18, 16)) if (!id(r, 8)) surveyed.push_back(id(r, 12));
        sorted(surveyed);
    }
    void chart() {
        collect(visited, c, 0x30);
        known = visited;
        each_id(c, 0xe0, [&](u32 sid) { known.push_back(sid); });
        known.insert(known.end(), owned.begin(), owned.end());
        sorted(known);
        systems.reserve(known.size());
        for (auto sid : known) if (get(System, sid)) systems.push_back(sid);
        collect_surveyed();
        auto intel = rows(c, 0x48, 1);
        obj("systems");
        for (auto sid : systems) {
            u64 s = get(System, sid);
            bool mine = has(owned, sid);
            bool seen = mine || (has(visited, sid) && sid < intel.count && byte(intel.data, sid) >= 3);
            u32 owner = mine ? player : empty;
            Text level;
            if (seen) {
                for (auto r : rows(s, 0x630, 4)) {
                    auto sb = get(Starbase, id(r));
                    if (!sb) continue;
                    level = def(sb, 0x890);
                    if (!mine) owner = id(get(Country, id(station_fleet(sb), 0x448)), 0x20);
                    break;
                }
            }
            index(sid);
            obj();
            flag("owned", mine);
            ref("owner_id", owner);
            str("starbase_level", level);
            fixed("x", raw(s, 0x4d0));
            fixed("y", raw(s, 0x4d8));
            collect(tmp, s, 0x558);
            flag("restricted", contains_id(c, 0x2c10, sid));
            arr("surveyed");
            for (u32 pid : tmp) {
                if (has(surveyed, pid)) number({}, pid);
                locations.push_back({sid, pid});
                planets.push_back(pid);
            }
            end_arr();
            arr("orbital_deposits");
            for (u32 pid : tmp) if (has(surveyed, pid)) orbital_deposits(pid);
            end_arr();
            tmp.clear();
            if (seen) for (auto lane : rows(s, 0x650, 32))
                if (has(systems, id(lane, 8))) tmp.push_back(id(lane, 8));
            std::sort(tmp.begin(), tmp.end());
            arr("neighbors");
            for (auto n : tmp) number({}, n);
            end_arr();
            flag("threat", has(threats, sid));
            end_obj();
        }
        end_obj();
        sorted(planets);
    }
    template<class F> void projects(F emit) {
        for (auto r : rows(c, 0x2990, 8)) {
            auto p = ptr(r);
            if (p && id(p, 0x1c8) <= 1) emit(p);
        }
    }
    void situation_log() {
        // 8E53D0, 8E4AD0, B4F6E0. Chain counters follow the definition's order.
        obj("situation_log");
        flag("track_all_situations", byte(c, 0x2f30) & 4);
        arr("event_chains");
        for (auto slot : rows(c, 0x2948, 8)) {
            auto chain = ptr(slot);
            if (!chain) continue;
            obj();
            str("key", def(chain, 0x18));
            obj("root");
            number("type", raw(chain, 0x28));
            number("id", id(chain, 0x30));
            end_obj();
            flag("pinned", byte(chain, 0x10));
            flag("tracked", byte(chain, 0x11));
            auto labels = rows(ptr(chain, 0x1b0), 0x10, 8);
            auto counts = rows(chain, 0x1a0, 4);
            obj("counters");
            for (u32 i = 0; i < labels.count && i < counts.count; ++i) {
                auto label = ptr(labels.data, 8*i);
                auto k = label ? name(label - 0x10) : Text{};
                if (!k.empty()) number(k, num(counts.data, 4*i));
            }
            end_obj();
            end_obj();
        }
        end_arr();
        keys("completed_event_chains", c, 0x2960);
        arr("points_of_interest");
        for (auto slot : rows(c, 0x29c0, 8)) {
            auto p = ptr(slot);
            if (!p) continue;
            obj();
            auto pid = load<uint16_t>(p + 0x3f0);
            number("poi_id", pid);
            auto symbols = rows(base + 0x2ad97b8, 0, 48);
            text("key", pid < symbols.count ? string_at(symbols.data + 48*pid + 16) : Text{});
            text("name", string_at(p + 0x28));
            text("description", string_at(p + 0x58));
            str("event_chain", def(p, 0xa8));
            obj("root");
            number("type", raw(p, 0xe8));
            number("id", id(p, 0xf0));
            end_obj();
            flag("has_location", byte(p, 0x3f2));
            flag("tracked", byte(p, 0x11));
            end_obj();
        }
        end_arr();
        auto ids = rows(c, 0x28f0, 4), pins = rows(c, 0x2920, 1), tracks = rows(c, 0x2908, 1);
        arr("missions");
        // 4.6.2 10f031d: the vector starts at 29e8, data at 29f0, size at 29fc.
        each_id(c, 0x29f0, [&](u32 mid) {
            u32 i = 0;
            while (i < ids.count && id(ids.data, 4*i) != mid) ++i;
            obj();
            number("mission_id", mid);
            flag("pinned", i < ids.count && i < pins.count && byte(pins.data, i));
            flag("tracked", i < ids.count && i < tracks.count && byte(tracks.data, i));
            end_obj();
        });
        end_arr();
        end_obj();
    }
    void special_projects() {
        struct Research { Text area; u64 row; };
        std::pmr::unordered_map<u32, Research> queued{&scratch};
        for (u32 i = 0; i < 3; ++i)
            for (auto r : rows(c, 0x1af0 + 0x18*i, 0x28))
                if (id(r, 0x20) != empty) queued[id(r, 0x20)] = {areas[i], r};
        arr("special_projects");
        projects([&](u64 p) {
            auto pid = id(p, 0x1c);
            auto d = ptr(p, 0x28);
            auto k = name(d);
            auto it = queued.find(pid);
            auto order = project_orders.find(pid);
            bool researching = num(p, 0x1c8) == 1;
            obj();
            number("project_id", pid);
            flag("pinned", byte(p, 0x10));
            flag("tracked", byte(p, 0x11));
            str("key", k);
            str("status", researching ? "in_progress" : "available");
            flag("is_researching", researching);
            number("days_left", num(p, 0x20));
            ref("research_fleet_id", order == project_orders.end() ? empty : order->second.fleet);
            if (it != queued.end()) {
                str("area", it->second.area);
                number("progress", raw(it->second.row, 0x10));
                number("queue_date", num(it->second.row, 0x24));
            } else {
                // Conversion and debris branches require the engine's area getter.
                u32 area = !k.empty() && !num(p, 0x1ec) && id(p, 0x30) == empty ? byte(d, 0x618) : empty;
                str("area", area < 3 ? areas[area] : Text{});
                if (order != project_orders.end()) number("progress", order->second.progress);
                else str("progress", {});
                str("queue_date", {});
            }
            auto type = num(p, 0x40);
            auto target = id(p, 0x44);
            auto carrier = id(p, 0x48);
            auto tag = byte(p, 0x4c);
            auto planet = !tag ? carrier : empty;
            ref("planet_id", type == 2 && target != empty ? target : planet);
            ref("system_id", type == 4 ? target : empty);
            ref("ship_id", type == 0 ? target : empty);
            ref("fleet_id", type == 3 ? target : empty);
            ref("carrier_planet_id", planet);
            ref("carrier_ship_id", tag == 1 ? carrier : empty);
            ref("debris_id", id(p, 0x30));
            ref("ambient_object_id", id(p, 0x50));
            if (!k.empty() && byte(d, 0x9fa)) number("conditional_cost", raw(d, 0xb8));
            else str("conditional_cost", {});
            end_obj();
        });
        end_arr();
    }
    i64 army_strength(u64 army) {
        // ARMY_MILITARY_POWER_TIP (8F3D7F) returns a fixed-point value.
        i64 value = 0;
        call<i64*>(0x8f59c0, army, &value);
        return value;
    }
    void visible_colonies(bool strength = false) {
        auto intel = rows(c, 0x48, 1);
        if (strength) collect(visited, c, 0x30);
        arr(strength ? "garrisons" : "visible_colonies");
        all(Colony, [&](u32 cid, u64 col) {
            if (byte(col, 0x10fc)) return;
            auto pid = id(col, 0x10f8);
            auto p = get(Planet, pid);
            auto owner = id(p, 0xd0), sid = id(p, 0x50);
            if (owner == empty || id(p, 0xe0) != cid || sid == empty) return;
            auto controller = id(p, 0x540);
            // Occupied home colonies live in colonies, not visible_colonies.
            // Include their defenders only in the same fair, visibility-gated quote.
            if (owner == player && (!strength || controller == empty || controller == player)) return;
            // EvalDynamic mode 1 is an empire query, never observer access.
            if ((strength || !observer) &&
                !(has(visited, sid) && sid < intel.count && byte(intel.data, sid) >= 3)) {
                bool mine = has(owned, sid);
                if (strength) each_id(get(System, sid), 0x630, [&](u32 bid) {
                    if (id(station_fleet(get(Starbase, bid)), 0x448) == player) mine = true;
                });
                if (!mine) return;
            }
            u32 count = 0;
            i64 total = 0;
            each_id(get(Country, controller), 0x2b68, [&](u32 aid) {
                auto a = get(Army, aid);
                if (id(a, 0x170) == cid && id(a, 0x16c) == controller &&
                    id(a, 0x174) == empty && byte(a, 0x2c1)) {
                    ++count;
                    if (strength) total += army_strength(a);
                }
            });
            obj();
            if (strength) fixed("army_power", total);
            number("colony_id", cid);
            number("planet_id", pid);
            number("system_id", sid);
            number("owner_id", owner);
            ref("controller_id", controller);
            flag("occupied", controller != empty && controller != owner);
            number("garrison_count", count);
            end_obj();
        });
        end_arr();
    }
    void exploration() {
        obj("exploration");
        // 7842A8 / 7844E9: keep database slots even when skipping disabled links.
        arr("terraform_links");
        auto links = rows(global(0x33573f8), 0x58, 8);
        for (auto row : links) {
            auto link = ptr(row);
            u32 index = (row - links.data) / 8;
            if (!link || byte(link, 0x71) || id(link, 8) != index) continue;
            obj();
            number("link_index", index);
            str("from", def(link, 0x2d8));
            str("to", def(link, 0x2e0));
            end_obj();
        }
        end_arr();
        arr("surveyed_planets");
        for (auto [sid, pid] : locations) {
            if (!has(surveyed, pid)) continue;
            auto p = get(Planet, pid);
            if (!p) continue;
            obj();
            number("planet_id", pid);
            number("system_id", sid);
            str("planet_class", def(p, 0x148));
            number("planet_size", num(p, 0x150));
            ref("owner_id", id(p, 0xd0));
            ref("controller_id", id(p, 0x540));
            ref("colony_id", id(p, 0xe0));
            ref("orbital_station_id", id(p, 0x560));
            if (has(owned, sid)) {
                auto process = ptr(p, 0xd00);
                flag("terraforming_by_player",
                     ptr(process) == base + 0x2532798 && id(process, 0x28) == player);
            }
            end_obj();
        }
        end_arr();
        u64 sentinel = global(0x33586c0);
        for (bool anomaly : {false, true}) {
            arr(anomaly ? "anomalies" : "colonizable_planets");
            for (auto [sid, pid] : locations) {
                u64 p = get(Planet, pid);
                if (!p) continue;
                Text type;
                if (anomaly) {
                    auto a = ptr(p, 0x580);
                    if (a == sentinel || name(a).empty()) continue;
                } else {
                    auto cls = ptr(p, 0x148);
                    if (!cls || id(p, 0xd0) != empty || id(p, 0xe0) != empty ||
                        !(byte(cls, 0x648) & 0x80)) continue;
                    type = name(cls);
                    if (type.empty()) continue;
                }
                obj();
                number("planet_id", pid);
                number("system_id", sid);
                if (!anomaly) {
                    str("planet_class", type);
                    number("planet_size", num(p, 0x150));
                } else {
                    auto a = ptr(p, 0x580);
                    str("key", name(a));
                    number("level", num(a, 0x98));
                    auto it = anomaly_orders.find(pid);
                    bool found = it != anomaly_orders.end();
                    flag("researching", found);
                    ref("fleet_id", found ? it->second.fleet : empty);
                    if (found) number("progress", it->second.progress);
                    else str("progress", {});
                }
                end_obj();
            }
            end_arr();
        }
        arr("archaeological_sites");
        all(Site, [&](u32 sid, u64 s) {
            if (!has(planets, id(s, 0xa4))) return;
            if (!observer && !contains_id(s, 0xc8, player)) return;
            obj();
            number("site_id", sid);
            // B9FCF0 takes the container at +20/+38. Its vector starts 8 bytes in.
            flag("pinned", contains_id(s, 0x28, player));
            flag("tracked", contains_id(s, 0x40, player));
            ref("planet_id", id(s, 0xa4));
            str("type", def(s, 0xe0));
            // Site and rift writers 8A12E0 / E7F4E0 use record + 0x10.
            ref("last_excavator_country_id", id(s, 0xa8));
            ref("excavator_fleet_id", id(s, 0xac));
            number("stage", num(s, 0x78));
            number("clues", num(s, 0xe8));
            number("last_roll", num(s, 0xf0));
            fixed("days_left", raw(s, 0xf8));
            flag("locked", byte(s, 0x178));
            number("difficulty", num(s, 0xf4));
            // 0x8A5880 serializes chapters. 0x8A5670 expires by event box.
            arr("events");
            for (auto e : rows(s, 0xb8, 0x1f8)) {
                if (!observer && id(e, 0x18c) != player) continue;
                obj();
                flag("expired", byte(e, 8));
                str("key", name(ptr(ptr(e, 0x10))));
                ref("owner_id", id(e, 0x18c));
                number("index", num(e, 0x1f0));
                ref("player_event_id", id(e, 0x1f4));
                end_obj();
            }
            end_arr();
            // 8A0950 / 8A0B30. One completion per stage, not per site.
            arr("completed_stages");
            for (auto entry : rows(s, 0x68, 8)) {
                obj();
                ref("country_id", id(entry));
                date("date", num(entry, 4));
                end_obj();
            }
            end_arr();
            arr("log");
            for (auto entry : rows(s, 0x88, 0x78)) {
                obj();
                date("date", num(entry, 0x60));
                number("clues", num(entry, 0x64));
                number("total", num(entry, 0x68));
                number("roll", num(entry, 0x6c));
                number("bonus", num(entry, 0x70));
                number("difficulty", num(entry, 0x74));
                end_obj();
            }
            end_arr();
            end_obj();
        });
        end_arr();
        arr("astral_rifts");
        all(Rift, [&](u32 rid, u64 r) {
            if (!has(systems, id(r, 0xa0))) return;
            obj();
            number("rift_id", rid);
            flag("pinned", contains_id(r, 0x28, player));
            flag("tracked", contains_id(r, 0x40, player));
            ref("system_id", id(r, 0xa0));
            str("type", def(r, 0x1f0));
            ref("owner_id", id(r, 0x120));
            ref("explorer_fleet_id", id(r, 0x180));
            ref("leader_id", id(r, 0x184));
            ref("explorer_id", id(r, 0x188));
            flag("interactable", contains_id(r, 0x510, player));
            flag("explorable", contains_id(r, 0x528, player));
            number("clues", num(r, 0x414));
            number("last_roll", num(r, 0x430));
            fixed("days_left", raw(r, 0x450));
            number("difficulty", num(r, 0x41c));
            fixed("fail_probability", raw(r, 0x420));
            fixed("cumulated_fail_probability", raw(r, 0x428));
            constexpr Text states[] = {"waiting_for_explorer", "in_progress", "event_choice", "finished", "aborted"};
            auto status = byte(r, 0x410);
            str("status", status < std::size(states) ? states[status] : Text{});
            end_obj();
        });
        end_arr();
        std::pmr::unordered_map<u32, u32> origins{&scratch};
        for (u32 sid : systems) each_id(get(System, sid), 0x670, [&](u32 bid) {
            origins[bid] = sid;
        });
        arr("bypasses");
        for (u32 sid : systems) each_id(get(System, sid), 0x670, [&](u32 bid) {
            auto b = get(Bypass, bid);
            auto type = ptr(b, 0x50);
            auto link = id(b, 0x18);
            auto it = origins.find(link);
            obj();
            number("bypass_id", bid);
            number("system_id", sid);
            text("type", type ? string_at(type + 0x28) : Text{});
            flag("active", byte(b, 0x68));
            ref("linked_to", link);
            ref("linked_system_id", it != origins.end() && get(Bypass, link) ? it->second : empty);
            ids("connections", b, 0x28);
            end_obj();
        });
        end_arr();
        end_obj();
    }

    static bool has_trait_choice(u64 l) {
        return num(l, 0x77c) || (num(l, 0x764) && num(l, 0x8f0) > 0);
    }
    void leaders(Text k, u64 p, u32 off) {
        constexpr Text types[] = {"", "planet", "ship", "army", "empire", "galactic_community",
            "federation", "spy_network", "first_contact_system", "council_position", "shroud",
            "ideology", "none"};
        collect(tmp, p, off);
        arr(k);
        for (auto lid : tmp) {
            u64 l = get(Leader, lid);
            if (!l) continue;
            u8 tag = byte(l, 0x110);
            obj();
            number("leader_id", lid);
            str("class", def(l, 0xe0));
            number("level", num(l, 0x928));
            keys("traits", l, 0x900);
            number("age", num(l, 0x108));
            number("experience", raw(l, 0xf0));
            number("trait_picks", num(l, 0x74c));
            number("cooldown", num(l, 0x748));
            flag("has_trait_choice", has_trait_choice(l));
            ref("owner_id", id(l, 0xd8));
            ref("location_position", tag ? id(l, 0x11c) : empty);
            arr("trait_options");
            keys_tmp.clear();
            for (u32 pos : {0x770, 0x758}) for (auto r : rows(l, pos, 8)) {
                auto k = name(ptr(r));
                if (k.empty() || std::find(keys_tmp.begin(), keys_tmp.end(), k) != keys_tmp.end()) continue;
                keys_tmp.push_back(k);
                str({}, k);
            }
            end_arr();
            constexpr Text tasks[] = {"improve_relations", "harm_relations",
                "galactic_community/galactic_empire", "federation", "ideology", "first_contact",
                "strengthen_imperial_authority", "undermine_imperial_authority", "spy_network",
                "patron_attunement", "none", "none"};
            u32 task = id(l, 0x114);
            str("assignment", task < std::size(tasks) ? tasks[task] : Text{});
            flag("is_envoy", num(ptr(l, 0xe0), 0x1a8) & 0x2000);
            str("location_type", tag < std::size(types) ? types[tag] : Text{});
            ref("location_id", tag ? id(l, 0x118) : empty);
            ref("council_position_id", byte(l, 0x120) ? id(l, 0x128) : empty);
            end_obj();
        }
        end_arr();
    }
    u64 leader_pool() {
        for (int i = 0; i < 11; ++i) {
            auto module = ptr(c, 0x2f38 + 8 * i);
            if (ptr(module) == base + 0x2590a00) return module;
        }
        return 0;
    }
    void administration() {
        leaders("leaders", c, 0x2b50);
        leaders("leader_pool", leader_pool(), 0x28);
        arr("council_positions");
        all(Position, [&](u32 pid, u64 p) {
            if (id(p, 0x18) != player) return;
            obj();
            number("position_id", pid);
            str("type", def(p, 0x20));
            ref("leader_id", id(p, 0x1c));
            end_obj();
        });
        end_arr();
        arr("sectors");
        all(Sector, [&](u32 sid, u64 s) {
            if (id(s, 0x168) != player) return;
            obj();
            number("sector_id", sid);
            str("type", def(s, 0x170));
            ref("capital_colony_id", id(s, 0x16c));
            ids("systems", s, 0x140);
            flag("auto_expand", byte(s, 0x35c));
            end_obj();
        });
        end_arr();
        // A09230 serializes separate per-country vectors of whole units.
        auto market = ptr(game, 0x950);
        auto slot = player & 0xffffff;
        auto countries = rows(market, 0x110, 4);
        obj("market_totals");
        if (slot < countries.count && id(countries.data, slot * 4) == player) {
            for (u32 offset : {0xe0, 0xf8}) {
                auto records = rows(market, offset, 0x18);
                auto amounts = slot < records.count ? rows(records.data + slot * 0x18, 8, 4) : Rows{};
                obj(offset == 0xe0 ? "bought" : "sold");
                for (u32 i = 0; i < amounts.count && i < resources.size(); ++i) {
                    auto quantity = num(amounts.data, i * 4);
                    if (quantity && !resources[i].empty()) number(resources[i], quantity);
                }
                end_obj();
            }
        }
        end_obj();
        arr("monthly_trades");
        for (auto r : rows(market, 0x60, 0x30)) {
            if (id(r, 0x1c) != player) continue;
            obj();
            number("trade_id", num(r, 0x28));
            int type = num(r, 0x18);
            str("type", type == 0 ? "market_buy" : type == 1 ? "market_sell" : "not_set");
            str("resource", def(r, 0x10));
            number("amount", num(r, 0x20));
            number("price", num(r, 0x24));
            end_obj();
        }
        end_arr();
        arr("situations");
        all(Situation, [&](u32 sid, u64 s) {
            if (id(s, 0x204) != player) return;
            obj();
            number("situation_id", sid);
            flag("pinned", byte(s, 0x30));
            flag("tracked", byte(s, 0x31));
            obj("target");
            number("type", raw(s, 0x1e0));
            number("id", id(s, 0x1e8));
            end_obj();
            str("type", def(s, 0x208));
            u64 approach = ptr(s, 0x210);
            str("approach", approach ? name(approach - 8) : Text{});
            fixed("progress", raw(s, 0x218));
            fixed("last_month_progress", raw(s, 0x220));
            number("stage", num(s, 0x578));
            flag("locked", byte(s, 0x661));
            arr("stage_flags");
            for (auto item : rows(s, 0x640, 1)) flag({}, byte(item, 0));
            end_arr();
            arr("stage_durations");
            for (auto range : rows(s, 0x588, 16)) {
                obj();
                fixed("start", raw(range, 0));
                fixed("end", raw(range, 8));
                end_obj();
            }
            end_arr();
            end_obj();
        });
        end_arr();
    }
    void player_menus() {
        // B9B672 / 87B330. Preserve UI indices even when a slot is empty.
        auto archive = ptr(c, 0x2f78);
        const bool present = archive && archive != global(0x3359798);
        auto exhibit = [&](u32 ref_id, u32 category, u32 position) {
            auto ex = get(Exhibit, ref_id);
            if (!ex || id(ex, 0x14) != player) return;
            obj();
            number("exhibit_id", ref_id);
            if (category != empty) {
                number("exhibition_index", category);
                number("exhibit_index", position);
            }
            number("state_code", byte(ex, 0x18));
            flag("activated", byte(ex, 0x19));
            str("specimen", def(ex, 0x28));
            end_obj();
        };
        obj("grand_archive");
        if (present)
            flag("auto_buy", byte(archive, 0xe8));
        arr("exhibits");
        if (present) {
            u32 category = 0;
            for (auto group : rows(archive, 0x28, 24)) {
                u32 position = 0;
                for (auto item : rows(group, 8, 4)) {
                    exhibit(id(item), category, position);
                    ++position;
                }
                ++category;
            }
        }
        end_arr();
        // 87BF02 removes the exact ID from storage, independently of the display.
        arr("storage");
        if (present)
            for (auto item : rows(archive, 0x40, 4))
                exhibit(id(item), empty, empty);
        end_arr();
        end_obj();
        arr("contracts");
        all(Contract, [&](u32 ref_id, u64 m) {
            if (id(m, 0x190) != player && id(m, 0x194) != player) return;
            obj();
            number("contract_id", ref_id);
            str("type", def(m, 0x18));
            ref("operator_id", id(m, 0x190));
            ref("issuer_id", id(m, 0x194));
            flag("aborted", id(m, 0x258) == 4);
            end_obj();
        });
        end_arr();
    }
    void espionage() {
        for (bool ops : {false, true}) {
            arr(ops ? "espionage_operations" : "spy_networks");
            each_id(c, 0x30c8, [&](u32 nid) {
                auto n = get(Network, nid);
                if (id(n, 0x18) != player) return;
                if (!ops) {
                    obj();
                    number("spy_network_id", nid);
                    ref("target_country_id", id(n, 0x1c));
                    fixed("level", raw(n, 0x28));
                    number("owner_id", player);
                    ref("envoy_id", id(n, 0x20));
                    ids("assets", n, 0x38);
                    ids("active_operations", n, 0x68);
                    end_obj();
                    return;
                }
                each_id(n, 0x68, [&](u32 oid) {
                    auto op = get(Operation, oid);
                    if (id(op, 0xac) != nid) return;
                    obj();
                    number("operation_id", oid);
                    str("type", def(op, 0x78));
                    ref("target_id", ptr(op, 0x9c) ? empty : id(op, 0x90));
                    number("stage", num(op, 0x2ec));
                    flag("auto_accept", byte(op, 0x2f0) & 2);
                    end_obj();
                });
            });
            end_arr();
        }
        arr("first_contacts");
        all(Contact, [&](u32 cid, u64 r) {
            if (id(r, 0x2c) != player) return;
            obj();
            number("first_contact_id", cid);
            ref("stage_event_id", ptr(r, 0xc8) ? id(r, 0x274) : empty);
            flag("stage_event_expired", byte(r, 0xc0));
            flag("pinned", byte(r, 0x20));
            flag("tracked", byte(r, 0x21));
            auto stage = def(r, 0x38);
            if (!stage.empty() && stage.find_first_not_of("0123456789") == Text::npos) {
                key("stage");
                while (stage.size() > 1 && stage.front() == '0') stage.remove_prefix(1);
                out += stage;
            } else str("stage", stage);
            number("clues", num(r, 0x48));
            number("owner_id", player);
            ref("system_id", id(r, 0x28));
            number("target_country_id", id(r, 0x30));
            ref("envoy_id", id(r, 0x34));
            number("date", num(r, 0x40));
            number("last_roll", num(r, 0x50));
            number("difficulty", num(r, 0x54));
            number("days_left", raw(r, 0x58));
            fixed("remaining_days", raw(r, 0x58));
            constexpr Text statuses[] = {"in_progress", "locked", "finished", "aborted"};
            auto status = byte(r, 0x320);
            str("status", statuses[status < 4 ? status : 0]);
            flag("completed", status == 2);
            flag("blocked", status == 1);
            end_obj();
        });
        end_arr();
    }
    void terms(u64 a) {
        date("date_added", num(a, 0x20));
        date("date_changed", num(a, 0x24));
        number("active_status", num(a, 0x28));
        auto t = a + 0x68;
        flag("has_cooldown_on_first_renegotiation", byte(t, 0x8b));
        obj("discrete_terms");
        for (auto r : rows(t, 8, 16)) {
            auto k = def(r, 0), v = def(r, 8);
            if (!k.empty() && !v.empty()) str(k, v);
        }
        end_obj();
        obj("resource_subsidies");
        for (auto r : rows(t, 0x20, 16)) {
            auto k = def(r, 0);
            if (k.starts_with("resource_subsidies_")) k.remove_prefix(19);
            if (!k.empty()) fixed(k, raw(r, 8));
        }
        end_obj();
    }
    void laws(u64 p) {
        auto buckets = ptr(p, 0x2e8);
        int remaining = num(p, 0x2f0);
        i64 n = i64(num(p, 0x2f4)) + 1 + byte(p, 0x2f8);
        auto categories = rows(global(0x3357760), 0x58, 8);
        int central = 0;
        obj("laws");
        if (buckets && remaining > 0 && remaining <= n && n <= max_bytes / 24) {
            for (i64 i = 0; i < n && remaining; ++i) {
                auto row = buckets + 24 * i;
                if (!byte(row, 4)) continue;
                --remaining;
                auto idx = id(row, 8);
                if (idx >= categories.count) continue;
                auto cat = ptr(categories.data, 8 * idx), law = ptr(row, 16);
                if (!cat || byte(cat, 0x71) || !law || ptr(law, 0x370) != cat) continue;
                auto k = name(cat), v = name(law);
                if (k.empty() || v.empty()) continue;
                str(k, v);
                if (byte(cat, 0x170) & 1) central = num(law, 0x26c);
            }
        }
        end_obj();
        if (central) number("centralization", central);
        else str("centralization", {});
        arr("proposed_law_votes");
        for (auto r : rows(p, 0x2d0, 16)) {
            auto k = def(r, 0);
            if (k.empty()) continue;
            obj();
            str("law", k);
            date("date", num(r, 8));
            end_obj();
        }
        end_arr();
    }
    void pending_votes(u64 f) {
        arr("pending_votes");
        each_id(f, 0x98, [&](u32 cid) {
            for (auto r : rows(get(Country, cid), 0x1e00, 0x30)) {
                auto a = ptr(r, 8);
                if (ptr(a) != base + 0x25ab050 || !byte(a, 0x48) ||
                    id(ptr(a, 0x40), 0x88) != 0x4135 || !ptr(a, 0x30) ||
                    id(a, 0x30) != cid || !contains_id(f, 0x98, id(a, 0x20))) continue;
                obj();
                number("proposal_id", ptr(a, 0x30));
                ref("actor_id", id(a, 0x20));
                ref("recipient_id", id(a, 0x24));
                str("law", def(a, 0x50));
                date("date", num(r, 0x10));
                arr("votes");
                for (auto v : rows(r, 0x20, 16)) {
                    obj();
                    ref("voter_id", id(v, 8));
                    number("vote", num(v, 12));
                    end_obj();
                }
                end_arr();
                end_obj();
            }
        });
        end_arr();
    }
    template<class F> void player_wars(F emit) {
        all(War, [&](u32 wid, u64 w) {
            for (u32 off : {0x88, 0xa0}) for (auto r : rows(w, off, 0x18)) {
                if (id(r, 8) == player) { emit(wid, w); return; }
            }
        });
    }
    void war_side(u64 w, bool attacker) {
        auto members = rows(w, attacker ? 0x88 : 0xa0, 0x18);
        arr(attacker ? "attackers" : "defenders");
        for (auto r : members) number({}, id(r, 8));
        end_arr();
        arr(attacker ? "attacker_details" : "defender_details");
        for (auto r : members) {
            obj();
            number("country_id", id(r, 8));
            ref("caller", id(r, 0xc));
            number("call_type", num(r, 0x10));
            number("fleets_gone_mia", num(r, 0x14));
            end_obj();
        }
        end_arr();
        auto main = id(members.data, 8);
        ref(attacker ? "main_attacker" : "main_defender", get(Country, main) ? main : empty);
        number(attacker ? "attacker_war_exhaustion" : "defender_war_exhaustion",
               raw(w, attacker ? 0x118 : 0x120));
        auto q = w + (attacker ? 0xd0 : 0xf0);
        str(attacker ? "attacker_war_goal" : "defender_war_goal", def(q, 8));
        obj(attacker ? "attacker_war_goal_details" : "defender_war_goal_details");
        ref("war_id", id(q, 0x10));
        ref("actor_id", id(q, 0x14));
        ref("target_id", id(q, 0x18));
        flag("win", byte(q, 0x1c));
        flag("accomplished", byte(q, 0x1d));
        end_obj();
    }
    void diplomacy() {
        arr("relations");
        relations(false);
        end_arr();
        arr("contacts");
        relations(true);
        end_arr();
        espionage();
        player_menus();
        arr("agreements");
        all(Agreement, [&](u32 aid, u64 a) {
            if (id(a, 0x18) != player && id(a, 0x1c) != player) return;
            obj();
            number("agreement_id", aid);
            ref("overlord_id", id(a, 0x18));
            ref("subject_id", id(a, 0x1c));
            str("preset", def(a, 0xd8));
            terms(a);
            end_obj();
        });
        end_arr();
        tmp.clear();
        if (!observer) {
            for (auto e : rows(c, 0x3058, 8)) {
                u64 r = ptr(e);
                if (r && (id(r, 0x120) & 0x10008)) {
                    u32 fid = id(get(Country, id(r, 12)), 0x20b8);
                    if (fid != empty) tmp.push_back(fid);
                }
            }
            sorted(tmp);
        }
        arr("federations");
        all(Federation, [&](u32 fid, u64 f) {
            if (!observer && !has(tmp, fid) && !contains_id(f, 0x98, player) &&
                !contains_id(f, 0xd8, player) && id(c, 0x20b8) != fid) return;
            obj();
            number("federation_id", fid);
            auto p = ptr(f, 0x80);
            str("name", {}); // No VERIFIED federation name layout.
            str("type", def(p, 0x1a0));
            date("next_rotation", num(f, 0x8c));
            ids("associates", f, 0xd8);
            if (p) {
                number("level", num(p, 8));
                fixed("experience", raw(p, 0x1a8));
                fixed("base_cohesion", raw(p, 0x1b8));
                fixed("cohesion", raw(p, 0x1c0));
            } else {
                for (Text k : {"level", "experience", "base_cohesion", "cohesion"}) str(k, {});
            }
            laws(p);
            pending_votes(f);
            ref("leader_id", id(f, 0x100));
            ids("members", f, 0x98);
            end_obj();
        });
        end_arr();
        auto g = ptr(game, 0x550);
        obj("galactic_community");
        bool active = false;
        each_id(g, 0x188, [&](u32) { active = true; });
        flag("active", active);
        flag("is_member", contains_id(g, 0x188, player));
        ids("members", g, 0x188);
        ref("voting_resolution_id", id(g, 0x2d0));
        ids("proposed_resolution_ids", g, 0x1d0);
        end_obj();
        arr("wars");
        player_wars([&](u32 wid, u64 w) {
            obj();
            number("war_id", wid);
            fixed("attacker_exhaustion", raw(w, 0x118));
            fixed("defender_exhaustion", raw(w, 0x120));
            number("start_date", num(w, 0xc8));
            number("end_date", num(w, 0xcc));
            ref("instigator", id(w, 0x128));
            flag("have_defender_war_goal", byte(w, 0x110));
            war_side(w, true);
            war_side(w, false);
            arr("occupation_history");
            for (auto r : rows(w, 0xb8, 0x70)) {
                auto kind = num(r, 0x5c);
                if (kind != 2 && kind != 3) continue;
                obj();
                str("type", kind == 2 ? "planet_occupation" : "system_occupation");
                ref("system_id", id(r, 0x40));
                ref("colony_id", id(r, 0x44));
                number("date", num(r, 0x58));
                flag("attacker_victory", byte(r, 0x68));
                end_obj();
            }
            end_arr();
            end_obj();
        });
        end_arr();
    }
    void army_details() {
        arr("army_details");
        each_id(c, 0x2b68, [&](u32 aid) {
            auto a = get(Army, aid);
            if (id(a, 0x16c) != player || !byte(a, 0x2c1)) return;
            auto colony = get(Colony, id(a, 0x170));
            auto target = id(colony, 0x10f8);
            auto tag = byte(colony, 0x10fc);
            obj();
            number("army_id", aid);
            number("owner_id", player);
            str("type", def(a, 0x138));
            number("health", raw(a, 0x140));
            number("max_health", raw(a, 0x148));
            number("experience", raw(a, 0x150));
            number("morale", raw(a, 0x158));
            ref("colony_id", id(a, 0x170));
            ref("ship_id", id(a, 0x174));
            ref("spawning_colony", id(a, 0x178));
            ref("ground_combat", id(a, 0x184));
            ref("planet_id", !tag && get(Planet, target) ? target : empty);
            ref("colony_ship_id", tag == 1 && get(Ship, target) ? target : empty);
            end_obj();
        });
        end_arr();
    }
    void focus(bool details) {
        obj(details ? "empire_focus" : "focus");
        str("priority", def(ptr(c, 0x3c38), 8));
        arr("active_cards");
        each_id(c, 0x3b60, [&](u32 cid) {
            if (auto card = get(Focus, cid)) {
                obj();
                number("card_id", cid);
                str("type", def(card, 0x18));
                number("status", byte(card, 0x20));
                if (details) flag("completed", byte(card, 0x20) == 1);
                end_obj();
            }
        });
        end_arr();
        if (details) {
            number("next_dismiss_date", num(c, 0x3c00));
            number("next_change_date", num(c, 0x3c28));
            arr("priorities");
            for (auto r : rows(c, 0x3c18, 0x18))
                if (auto k = def(r, 8); !k.empty()) str({}, k);
            end_arr();
            arr("categories");
            for (auto r : rows(c, 0x3c50, 0x40)) {
                auto current = ptr(r, 0x30);
                obj();
                str("category", def(r, 0x10));
                str("current", name(current));
                number("progress", num(r, 0x38));
                u32 i = 0, index = empty;
                u64 stage = 0;
                for (auto item : rows(r, 0x20, 0x18)) {
                    if (current && ptr(item, 8) == current) { index = i; stage = item; break; }
                    ++i;
                }
                ref("stage_index", index);
                if (stage) {
                    number("stage_progress", num(stage, 0x10));
                    number("stage_target", num(current, 0xe8));
                } else {
                    str("stage_progress", {});
                    str("stage_target", {});
                }
                end_obj();
            }
            end_arr();
        }
        end_obj();
    }
    void society() {
        arr("factions");
        all(Faction, [&](u32 fid, u64 f) {
            if (id(f, 0x28) != player) return;
            obj();
            number("faction_id", fid);
            str("type", def(f, 0x20));
            fixed("support", raw(f, 0x48));
            fixed("approval", raw(f, 0x58));
            number("support_power", raw(f, 0x50));
            ids("members", f, 0xc0);
            number("last_month_pops", num(f, 0x230));
            number("pops_change", num(f, 0x234));
            end_obj();
        });
        end_arr();
        focus(false);
        focus(true);
        army_details();
        arr("megastructures");
        all(Mega, [&](u32 mid, u64 m) {
            if (id(m, 0x1d0) != player && !has(systems, id(m, 0x1c8))) return;
            obj();
            number("megastructure_id", mid);
            str("type", def(m, 0x178));
            ref("system_id", id(m, 0x1c8));
            ref("planet_id", id(m, 0x6d0));
            ref("owner", id(m, 0x1d0));
            if (id(m, 0x1d0) == player) {
                flag("is_dismantling", byte(m, 0xc2d));
                if (byte(m, 0xc2d)) date("dismantle_finish_date", num(m, 0x6e4));
            }
            ref("build_queue_id", id(m, 0x18c));
            end_obj();
        });
        end_arr();
        ids("armies", c, 0x2b68);
        ids("species", c, 0x3948);
        arr("species_details");
        each_id(c, 0x3948, [&](u32 sid) {
            if (auto s = get(Species, sid)) {
                obj();
                number("species_id", sid);
                str("class", def(s, 0x18));
                text("portrait", string_at(s + 0x190));
                keys("traits", s, 0x1c0);
                end_obj();
            }
        });
        end_arr();
    }
    void world() {
        str("mode", observer ? "observer" : "fair");
        obj("clock");
        date("date", now);
        number("raw", now);
        number("speed", num(app, 0x590));
        flag("paused", byte(app, 0x594));
        flag("locked", byte(app, 0x595));
        end_obj();
        text("empire_name", string_at(c + 0x18c0));
        str("country_type", def(c, 0x2f28));
        Text version((const char*)(base + 0x24e60e0), 0x16);
        while (!version.empty() && !version.back()) version.remove_suffix(1);
        text("version", version, true);
        origin(c);
        empire(c, true);
        research();
        events();
        domestic();
        proposals();
        diplomatic_replies();
        colonies();
        fleets();
        starbases();
        special_projects();
        situation_log();
        chart();
        visible_colonies();
        exploration();
        administration();
        diplomacy();
        war_records();
        society();
        if (galaxy) {
            arr("all_countries");
            countries();
            end_arr();
            arr("all_fleets");
            all(Fleet, [&](u32 fid, u64 f) { fleet(fid, f, true, true); });
            end_arr();
        }
    }
    // stage26 Cost/JobUI: non-owning CResourceTable. Both views point at
    // the same zeroed buffer. Never destroy a borrowed vector as an owning one.
    struct Output {
        struct Vector { i64* data; u32 capacity, count; void* aux; };
        struct Aux { u64 vt; i64* data; u32 count; };
        Vector* table = &v;
        Vector v;
        Aux aux;
        Output(i64* data, u32 n) : v{data, n, n, &aux}, aux{base + 0x25366a0, data, n} {}
        void validate() const {
            if (table != &v || v.data != aux.data || v.count != aux.count ||
                v.capacity != aux.count || v.aux != &aux) throw Memory;
        }
        void reset() {
            validate();
            std::fill_n(v.data, v.count, 0);
        }
    };
    static_assert(offsetof(Output, v) == 8 && offsetof(Output, aux) == 32);
    void deadline() {
        if (GetTickCount64() >= j.deadline) throw Timeout;
    }
    void tech_price(u64 tech) {
        if (!tech || tech == global(0x3358040)) return;
        auto k = name(tech);
        if (k.empty()) return;
        auto lookup = rows(c, 0x1aa0 + 0x38, 4);
        auto completed = rows(c, 0x1aa0 + 0x20, 0x28);
        u32 idx = id(tech, 8);
        u32 row = idx < lookup.count ? id(lookup.data, 4 * idx) : empty;
        int level = 0;
        if (row < completed.count) {
            u64 r = completed.data + 0x28 * row;
            if (ptr(r, 0x10) != tech) throw Memory;
            level = num(r, 8);
            if (level < 0 || level == INT_MAX) throw Invalid;
        }
        i64 value = 0;
        call<i64*>(0x85c780, tech, &value, c, level + 1, u64(0));
        fixed(k, value);
    }
    // Both paths below use the +8 virtual slot with different return types.
    template<class R> static R slot8(u64 object) {
        auto fn = ptr(ptr(object), 8);
        if (!fn) return {};
#ifndef BRIDGE_HOST_TEST
        if (fn - base > UINT32_MAX || !code_rva(fn - base)) throw Memory;
#endif
        return reinterpret_cast<R (*)(u64)>(fn)(object);
    }
    u32 project_system(u64 p) {
        int type = num(p, 0x40);
        auto target = id(p, 0x44);
        if (type == 4) return get(System, target) ? target : empty;
        if (target == empty || (type != 0 && type != 2 && type != 3)) return empty;
        auto object = call<u64>(0x92ef70, type, target);
        auto sid = id(slot8<u64>(object), 0x20);
        return get(System, sid) ? sid : empty;
    }
    // Stage 2.7 getters are confined to the existing full empire evaluation.
    // Raw fixed-point outputs match the new snapshot fields unless noted.
    void policy_dynamic() {
        number("ascension_perk_slots", call<int>(0x823080, c));
        auto g = ptr(c, 0x1db0);
        auto selected = ptr(g, 0x60);
        bool active = selected && ptr(g, 8) == c && slot8<u8>(selected);
        flag("council_agenda_ready", active && call<u8>(0x6f7cd0, g));
        i64 value = 0;
        if (active) {
            auto target = call<i64*>(0x4e6da0, selected, &value, c, u64(0));
            // Same scale as the original council_agenda_progress.
            if (target) fixed("council_agenda_target", *target);
            else str("council_agenda_target", {});
        } else str("council_agenda_target", {});
        value = 0;
        call<void>(0x8071a0, c, &value, u64(0));
        number("edict_fund", value);
        auto db = global(0x3357ad8);
        u32 count = rows(db, 0x58, 8).count;
        u32 resource = id(ptr(db, 0xe8), 8);
        if (resource < count && count <= 4096) {
            std::pmr::vector<i64> values(count, 0, &scratch);
            Output table(values.data(), count);
            call<void>(0x806400, c, &table);
            table.validate();
            number("edict_upkeep", values[resource]);
            // Same next-adoption quote used by IsValid at 518BF5.
            table.reset();
            call<void>(0x517530, &table, c, u64(0));
            table.validate();
            load_resources();
            amounts("tradition_cost", u64(table.table));
            // Both recruit commands use 805100 -> 84F840 for the candidate.
            arr("leader_hires");
            each_id(leader_pool(), 0x28, [&](u32 lid) {
                auto leader = get(Leader, lid);
                if (!leader) return;
                deadline();
                table.reset();
                call<void>(0x84f840, leader, &table, i64(100000), u64(0));
                table.validate();
                obj();
                number("leader_id", lid);
                amounts("cost", u64(table.table));
                end_obj();
            });
            end_arr();
        } else str("edict_upkeep", {});
        u32 available = 0;
        each_id(c, 0x2b50, [&](u32 lid) {
            auto l = get(Leader, lid);
            if ((num(ptr(l, 0xe0), 0x1a8) & 0x2000) && call<u8>(0x997d90, l)) ++available;
        });
        number("available_envoys", available);
    }
    void operations_dynamic() {
        visible_colonies(true);
        arr("army_strengths");
        each_id(c, 0x2b68, [&](u32 aid) {
            auto a = get(Army, aid);
            if (id(a, 0x16c) != player || !byte(a, 0x2c1)) return;
            obj();
            number("army_id", aid);
            fixed("army_power", army_strength(a));
            end_obj();
        });
        end_arr();
        arr("fleets");
        for (auto r : rows(c, 0x3178, 32)) {
            auto fid = id(r, 8);
            auto f = get(Fleet, fid);
            if (!f) continue;
            deadline();
            obj();
            number("fleet_id", fid);
            // Merge validation B5CEF1..B5CF70 skips exempt fleets, truncates
            // each command cost, and compares the sum with the largest limit.
            if (!call<u8>(0xd965c0, f)) {
                number("command_used", raw(f, 0x1288) / 100000);
                number("command_limit", call<int>(0xd899a0, f, u64(0)));
            }
            flag("can_upgrade", call<u8>(0xd952e0, f));
            flag("upgrading", call<u8>(0xd95290, f));
            end_obj();
        }
        end_arr();
        arr("spy_networks");
        each_id(c, 0x30c8, [&](u32 nid) {
            auto n = get(Network, nid);
            if (id(n, 0x18) != player) return;
            deadline();
            obj();
            number("spy_network_id", nid);
            number("current_level", call<int>(0x6e9c20, n, u64(0)));
            number("max_level", call<int>(0x6ea650, n, n + 0xe8, u64(0)));
            end_obj();
        });
        end_arr();
        arr("pending_proposals");
        incoming([&](u64 a) {
            deadline();
            obj();
            number("proposal_id", ptr(a, 0x30));
            flag("can_accept", call<u8>(0x7d0710, c, a, u8(1), u64(0)));
            end_obj();
        });
        end_arr();
        arr("wars");
        player_wars([&](u32 wid, u64 w) {
            obj();
            number("war_id", wid);
            for (u8 side : {1, 0}) {
                deadline();
                i64 ratio = 0;
                int first = 0, second = 0;
                call<void>(0x9ef000, w, &ratio, side, &first, &second);
                // Share of this side's assets under occupation.
                number(side ? "attacker_occupation_fraction" : "defender_occupation_fraction", ratio);
            }
            end_obj();
        });
        end_arr();
        arr("special_projects");
        projects([&](u64 p) {
            deadline();
            obj();
            number("project_id", id(p, 0x1c));
            ref("system_id", project_system(p));
            // 906F45 dereferences the definition on the ordinary fallback.
            if (!ptr(p, 0x28)) {
                str("area", {});
                str("total_research_cost", {});
                str("fleet_completion_threshold", {});
                end_obj();
                return;
            }
            auto area = call<u8>(0x906e90, p);
            str("area", area < 3 ? areas[area] : Text{});
            i64 cost = 0, threshold = 0;
            call<void>(0x905cf0, p, &cost, u64(0));
            call<void>(0x90d210, p, &threshold);
            flag("fleet_project", call<u8>(0x906f60, p));
            number("research_days", call<int>(0x90d0b0, p));
            number("total_research_cost", cost);
            number("fleet_completion_threshold", threshold);
            end_obj();
        });
        end_arr();
    }
    void empire_dynamic(u64 single) {
        obj();
        if (!single) {
            i64 value = 0;
            call<i64*>(0x812610, c, &value, u8(0), u8(0), u64(0));
            fixed("max_naval_capacity", value);
            policy_dynamic();
            operations_dynamic();
            obj("leader_capacities");
            for (auto r : rows(global(0x3357a08), 0x58, 8)) {
                deadline();
                auto cls = ptr(r);
                auto k = name(cls);
                if (!k.empty()) number(k, call<int>(0x812220, c, cls, u64(0)));
            }
            end_obj();
            obj("resource_caps");
            for (auto r : rows(global(0x3357ad8), 0x58, 8)) {
                deadline();
                auto res = ptr(r);
                auto k = name(res);
                if (k.empty()) continue;
                value = 0;
                call<i64*>(0x9b66b0, res, &value, c);
                fixed(k, value);
            }
            end_obj();
            arr("agreements");
            all(Agreement, [&](u32 aid, u64 a) {
                if (id(a, 0x18) != player && id(a, 0x1c) != player) return;
                auto subject = get(Country, id(a, 0x1c));
                if (!subject || !get(Country, id(a, 0x18)) ||
                    id(subject, 0x2af0) != id(a, 0x18)) return;
                obj();
                number("agreement_id", aid);
                value = 0;
                call<i64*>(0x7c5940, subject, &value, u64(0));
                fixed("monthly_loyalty", value);
                int months = 0, until = 0;
                if (call<u8>(0xbfdf40, a, &months, &until)) {
                    number("term_change_cooldown", months);
                    date("cooldown_until", until);
                } else {
                    str("term_change_cooldown", {});
                    str("cooldown_until", {});
                }
                end_obj();
            });
            end_arr();
            auto f = get(Federation, id(c, 0x20b8));
            if (auto p = ptr(f, 0x80); p && contains_id(f, 0x98, player)) {
                value = 0;
                call<i64*>(0xb3cf90, p, &value, f + 0x160, u64(0));
                number("federation_id", id(f, 8));
                fixed("cohesion_change", value);
            }
        }
        obj("tech_costs");
        if (single) tech_price(single);
        else {
            std::pmr::vector<u64> seen(&scratch);
            auto emit = [&](u64 tech) {
                if (!tech || std::find(seen.begin(), seen.end(), tech) != seen.end()) return;
                deadline();
                seen.push_back(tech);
                tech_price(tech);
            };
            for (int i = 0; i < 3; ++i) {
                emit(ptr(research_head(i), 0x18));
                for (auto r : rows(c, deck_offset(i), 8)) emit(ptr(r));
            }
        }
        end_obj();
        end_obj();
    }
    u64 owned_colony(u32 cid) {
        auto colony = get(Colony, cid);
        if (!colony || byte(colony, 0x10fc) || !contains_id(c, 0x2b80, cid)) throw Invalid;
        auto planet = get(Planet, id(colony, 0x10f8));
        if (!planet || id(planet, 0xe0) != cid || id(planet, 0xd0) != player) throw Invalid;
        return colony;
    }
    void colony_dynamic(u32 cid, Output& prod, Output& upkeep) {
        auto colony = owned_colony(cid);
        auto planet = get(Planet, id(colony, 0x10f8)) + 0x20;
        obj();
        number("colony_id", cid);
        // IncreasePlanetaryAscensionTier IsValid uses this cost vector at F00D36.
        call<int>(0xf013a0, colony, &prod, u64(0));
        prod.validate();
        amounts("ascension_cost", u64(prod.table));
        prod.reset();
        number("district_cap", call<int>(0xdec860, planet, u64(0)));
        number("built_districts", call<int>(0xef29a0, colony, u8(0)));
        // 1B369C0 (free_building_slots) counts built slots. EEC4A0 adds reservations.
        int capacity = 0, free = 0, available = 0;
        obj("zones");
        each_id(colony, 0x88, [&](u32 did) {
            auto district = get(District, did);
            each_id(district, 0x30, [&](u32 slot) {
                auto zid = id(get(Slot, slot), 0x20);
                auto z = get(Zone, zid);
                if (!z || !ptr(z, 0x20) || ptr(z, 0x18) != district) return;
                int cap = call<int>(0x4b8ca0, ptr(z, 0x20), district);
                int left = cap - num(z, 0x1b4);
                int queued = call<int>(0xf80010, colony, z, 0, 0, empty);
                int usable = std::max(0, left - queued);
                capacity += cap;
                free += left;
                available += usable;
                index(zid);
                obj();
                number("max_buildings", cap);
                number("free_slots", left);
                number("queued_buildings", queued);
                number("available_slots", usable);
                end_obj();
            });
        });
        end_obj();
        number("max_buildings", capacity);
        number("free_building_slots", free);
        number("available_building_slots", available);
        obj("district_type_caps");
        each_id(colony, 0x88, [&](u32 did) {
            auto d = ptr(get(District, did), 0x20);
            auto k = name(d);
            if (k.empty()) return;
            deadline();
            bool skip = call<u8>(0x4c9ea0, d, planet);
            obj(k);
            if (skip) str("cap", {});
            else number("cap", call<int>(0xded190, planet, d));
            number("built", call<int>(0xed0190, colony, d, u8(0)));
            flag("uncapped", skip);
            end_obj();
        });
        end_obj();
        arr("jobs_output");
        each_id(colony, 0x38, [&](u32 jid) {
            auto job = get(PopJob, jid);
            if (!job || id(job, 0x218) != cid || def(job, 0x18).empty()) return;
            deadline();
            prod.reset();
            upkeep.reset();
            if (raw(job, 0xf8) > 0) {
                i64 factor = 0;
                call<i64*>(0x459d40, job, &factor);
                call<void>(0x45c3c0, job + 0x18, &prod, factor, u64(0));
                call<void>(0x45d2e0, job + 0x18, &upkeep, factor, u64(0));
                if (rows(job, 0x148, 8).count)
                    call<void>(0x1369040, job, &prod, &upkeep, u64(0), u64(0));
            }
            obj();
            number("job_id", jid);
            str("type", def(job, 0x18));
            prod.validate();
            upkeep.validate();
            amounts("produces", u64(prod.table));
            amounts("upkeep", u64(upkeep.table));
            end_obj();
        });
        end_arr();
        end_obj();
    }
    void yields(u32 target, bool by_id, Output& a, Output& b, Output& third) {
        if (!by_id && !get(System, target)) throw Invalid;
        obj();
        if (!by_id) number("system_id", target);
        arr("deposits");
        bool found = false;
        collect_surveyed();
        if (by_id) tmp = surveyed;
        else collect(tmp, get(System, target), 0x558);
        for (auto pid : tmp) {
            if (!has(surveyed, pid)) continue;
            auto planet = get(Planet, pid);
            if (!planet || (!by_id && id(planet, 0x50) != target)) continue;
            each_id(planet, 0x60, [&](u32 did) {
                if (by_id && did != target) return;
                auto dep = get(Deposit, did), type = ptr(dep, 0x18);
                if (!type || blocker(type)) return;
                deadline();
                a.reset();
                b.reset();
                third.reset();
                call<void>(0x776190, dep, c, &a, &b, &third);
                a.validate();
                b.validate();
                third.validate();
                obj();
                number("planet_id", pid);
                number("deposit_id", did);
                str("type", name(type));
                obj("resources");
                for (size_t i = 0; i < resources.size(); ++i) {
                    i64 amount;
                    if (__builtin_add_overflow(a.v.data[i], b.v.data[i], &amount) ||
                        __builtin_add_overflow(amount, third.v.data[i], &amount)) throw Limit;
                    if (amount && !resources[i].empty()) fixed(resources[i], amount);
                }
                end_obj();
                end_obj();
                found = true;
            });
            if (by_id && found) break;
        }
        if (by_id && !found) throw Invalid;
        end_arr();
        end_obj();
    }
    // Only these four VT.* factories construct flat records containing
    // borrowed definitions and IDs. Dip shows the matching sized delete.
    u64 product = 0, product_size = 0;
    void release_product() {
        auto p = product;
        product = 0;
        if (p) call<void>(0x21ecddc, p, product_size);
    }
    void quote(u8 kind, u32 target, u64 definition, Output& cost, Output& other) {
        struct Product { u32 factory, vt, size, price, speed, work; };
        constexpr Product specs[] = {
            {0x789c80, 0x2585ba0, 0x20, 0xbd4f30, 0xbd4fe0, 0xbd5050},
            {0x7897a0, 0x2585af0, 0x18, 0xbccfd0, 0xbcd260, 0xbcd2d0},
            {}, // No VERIFIED design ID setter or embedded design destructor.
            {0x2981c0, 0x2532ee8, 0x20, 0x9da3a0, 0x9dc360, 0x9dc540},
            {0x46e5a0, 0x2560d50, 0x28, 0xb1fda0, 0xb1fe60, 0xb1ffc0},
        };
        if (kind >= std::size(specs) || kind == 2) throw Invalid;
        u64 colony = 0;
        if (kind == 3) {
            if (id(station_fleet(get(Starbase, target)), 0x448) != player) throw Invalid;
        } else colony = owned_colony(target);
        auto spec = specs[kind];
        if (global(spec.vt + 0x48) != base + spec.price ||
            global(spec.vt + 0x50) != base + spec.speed ||
            global(spec.vt + 0x58) != base + spec.work) throw Memory;
        product_size = spec.size;
        product = call<u64>(spec.factory);
        if (!product || ptr(product) != base + spec.vt) throw Memory;
        put(product + 8, definition);
        put(product + (kind == 4 ? 0x18 : 0x10), target);
        call<void>(spec.price, product, &cost, &other, u64(0));
        cost.validate();
        other.validate();
        i64 days = 0;
        if (kind == 1) {
            // The district work wrapper bcd2d0 draws a synchronized random
            // number at bcd30c even for a tooltip (planet_buildables.cpp:1186).
            // bcd55b delegates to the definition with the colony modifiers.
            // Use that evaluator directly, then the bdbd90 fixed-point ratio.
            i64 speed = 0, work = 0;
            call<i64*>(spec.speed, product, &speed, u64(0));
            call<i64*>(0x4cc120, definition, &work, colony + 0x170, u64(0));
            if (work < 0 || work > INT64_MAX / scale) throw Memory;
            days = speed > 0 ? work * scale / speed : -scale;
        } else call<i64*>(0xbdbd90, product, &days);
        obj();
        amounts("cost", u64(cost.table));
        fixed("build_days", days);
        end_obj();
    }
    // Packed <BIIQ records. Revalidate each definition against its typed
    // database on this pump, including the cached index and current pointer.
    void quote_batch(u32 nbytes, Output& cost, Output& other) {
        constexpr u32 registries[] = {0x3357a48, 0x3357aa8, 0, 0x3357428, 0x3357778};
        if (!nbytes || nbytes % 17 || nbytes / 17 > 256) throw Invalid;
        arr();
        for (u32 i = 0; i < nbytes / 17; ++i) {
            deadline();
            u8 kind = j.next<u8>();
            u32 target = j.next<u32>(), slot = j.next<u32>();
            u64 definition = j.next<u64>();
            if (j.status || kind >= std::size(registries) || !registries[kind] ||
                target == empty || !definition || (definition & 7)) throw Invalid;
            auto defs = rows(global(registries[kind]), 0x58, 8);
            if (defs.count > 8192 || slot >= defs.count || ptr(defs.data, 8 * slot) != definition ||
                byte(definition, 0x71) || name(definition).empty()) throw Invalid;
            cost.reset();
            other.reset();
            quote(kind, target, definition, cost, other);
            release_product();
        }
        end_arr();
    }
    void diplomacy_dynamic() {
        auto target = j.next<u32>(), token = j.next<u32>();
        auto wid = j.next<u32>(), term = j.next<u32>();
        auto other = get(Country, target);
        bool known_contact = false;
        for (auto row : rows(c, 0x3058, 8)) {
            auto r = ptr(row);
            if (id(r, 12) == target && (id(r, 0x120) & 8)) known_contact = true;
        }
        if (!other || other == c || !known_contact) throw Invalid;
        bool peace = token == 0x2d80;
        if (peace) {
            auto w = get(War, wid);
            auto a = id(rows(w, 0x88, 0x18).data, 8);
            auto b = id(rows(w, 0xa0, 0x18).data, 8);
            if (term > 2 || !((a == player && b == target) || (b == player && a == target)))
                throw Invalid;
        } else if (wid != empty || term != empty ||
                   (token && token != 0x33ba && token != 0x4125 && token != 0x36d5 &&
                    token != 0x2a4e && token != 0x3cfb && token != 0x413a)) throw Invalid;
        obj();
        number("target_id", target);
        number("opinion", call<int>(0x7d7010, c, other, u64(0)));
        number("their_opinion", call<int>(0x7d7010, other, c, u64(0)));
        if (token) {
            // AE4443 / AD75E4: score a temporary action without submitting a command.
            auto action = call<u64>(0xad1a40, token);
            if (!action) throw Memory;
            put(action + 0x20, player);
            put(action + 0x24, target);
            if (peace) {
                put(action + 0x58, player);
                put(action + 0x5c, target);
                put(action + 0x60, wid);
                put(action + 0x64, term);
            }
            int score = call<int>(0xca0a20, action, id(action, 0x4c), u64(0));
            call<void>(ptr(ptr(action)) - base, action, 1);
            str("action_key", action_key(token));
            number("acceptance", score);
        }
        end_obj();
    }
    void edict_quote(u64 edict, Output& cost, Output& upkeep) {
        bool known = false;
        for (auto r : rows(global(0x3357678), 0x58, 8))
            if (ptr(r) == edict) { known = true; break; }
        if (!known || !edict || byte(edict, 0x71)) throw Invalid;
        // AddEdict IsValid at 78FAC8 and the per-edict upkeep context at 8064E2.
        call<void>(0x805eb0, c, &cost, edict, u64(0));
        cost.validate();
        struct { u32 owner, expiry; u64 modifiers, definition; } context{
            player, empty, c + 0x3670, edict
        };
        call<void>(0x84a150, &context, &upkeep, i64(100000), u64(0));
        upkeep.validate();
        obj();
        amounts("cost", u64(cost.table));
        amounts("upkeep", u64(upkeep.table));
        end_obj();
    }
    void dynamic(u8 op) {
        u32 nbytes = j.size - j.pc;
        if (op == 5 && nbytes == 16) return diplomacy_dynamic();
        if (op == 1 && (nbytes == 0 || nbytes == 8)) {
            auto tech = nbytes ? j.next<u64>() : 0;
            if (nbytes && (!tech || (tech & 7) || tech == global(0x3358040) ||
                           name(tech).empty())) throw Invalid;
            empire_dynamic(tech);
            return;
        }
        if (!((op == 2 && nbytes == 4) || (op == 3 && nbytes == 13) ||
              (op == 4 && (nbytes == 4 || nbytes == 5)) || (op == 6 && nbytes == 8) ||
              op == 7)) throw Invalid;
        u8 kind = op == 3 ? j.next<u8>() : 0;
        u32 target = op == 6 || op == 7 ? player : j.next<u32>();
        if (target == empty || kind > 4 || kind == 2) throw Invalid;
        u64 definition = op == 3 ? j.next<u64>() : 0;
        if (op == 3 && (!definition || (definition & 7) || name(definition).empty())) throw Invalid;
        bool by_id = op == 4 && nbytes == 5;
        if (by_id && j.next<u8>() != 1) throw Invalid;
        u32 n = rows(global(0x3357ad8), 0x58, 8).count;
        if (!n || n > 4096) throw Memory;
        load_resources();
        if (resources.size() != n) throw Memory;
        std::pmr::vector<i64> values(3 * n, 0, &scratch);
        Output a(values.data(), n), b(values.data() + n, n), third(values.data() + 2*n, n);
        if (op == 2) colony_dynamic(target, a, b);
        else if (op == 3) quote(kind, target, definition, a, b);
        else if (op == 6) edict_quote(j.next<u64>(), a, b);
        else if (op == 7) quote_batch(nbytes, a, b);
        else yields(target, by_id, a, b, third);
    }
    // <4Q binding, followed by an optional <I target (6), <B mode (7)
    // or <BI mode,target (8). UINT32_MAX selects the bound player.
    int run() {
        game = j.next<u64>();
        app = j.next<u64>();
        u64 db = j.next<u64>();
        c = j.next<u64>();
        u8 mode = j.command == SnapEconomy ? 0 : j.next<u8>();
        u32 target = empty;
        if (j.command == SnapState || (j.command == SnapEconomy && j.size != 32))
            target = j.next<u32>();
        bool eval = j.command == EvalDynamic;
        if (j.status || (eval ? (mode < 1 || mode > 7) : (j.pc != j.size || mode > 1))) return Invalid;
        if (!game || !app || !db || game != global(0x3359b98) || app != global(0x335a3d8) ||
            db != global(0x335a1e8)) return Memory;
        if (bound_world.country && c != bound_world.country) return Memory;
        observer = mode == 1;
        galaxy = observer && target == empty;
        if (target != empty) {
            if (j.command == SnapState && !observer && target != id(c, 0x20)) return Invalid;
            if (j.command == SnapEconomy || target != id(c, 0x20)) c = get(Country, target);
        }
        player = id(c, 0x20);
        if (!c || player == empty || get(Country, player) != c || ptr(c, 0x1ab0) != c) return Memory;
        now = num(game, 0xc0);
        if (now < day_one || (now - day_one) % 24 || id(app, 0x590) > 5 ||
            byte(app, 0x594) > 1 || byte(app, 0x595) > 1) return Invalid;
        out.reserve(j.command == SnapState ? 256 << 10 : 64 << 10);
        if (eval) {
            if (byte(app, 0x595)) return Invalid;
            dynamic(mode);
        } else if (j.command == SnapCountries) {
            arr();
            if (observer) countries();
            else relations(true);
            end_arr();
        } else {
            obj();
            number("player_id", player);
            date("date", now);
            economy(c);
            if (j.command == SnapState) world();
            end_obj();
        }
        if (out.size() > max_bytes) return Limit;
        j.used = u32(out.size());
        return GetTickCount64() >= j.deadline ? Timeout : 0;
    }
};

__attribute__((noinline)) int snapshot(Job& job) {
    Snapshot snap(job);
    int result = guarded([](void* p) -> int {
        try { return static_cast<Snapshot*>(p)->run(); }
        catch (Error e) { return e; }
        catch (const std::bad_alloc&) { return Limit; }
    }, &snap);
    if (snap.product && guarded([](void* p) -> int {
        static_cast<Snapshot*>(p)->release_product();
        return 0;
    }, &snap)) return Memory;
    return result;
}

constexpr u32 ticks_per_turn = 0x2a35844;

void Job::restore_ticks() {
    if (!saved_ticks) return;
    put(base + ticks_per_turn, saved_ticks);
    saved_ticks = 0;
}

constexpr int safe_ticks(int requested, int now, int target, bool monthly) {
    int margin = target > now ? (target - now + 23) / 24 : 0;
    if (monthly) margin = std::min(margin, 30 - ((now - day_one) / 24) % 30);
    return std::min(requested, std::max(1, margin - 1));
}
static_assert(safe_ticks(8, day_one + 27*24, day_one + 40*24, true) == 2);
static_assert(safe_ticks(8, day_one + 29*24, day_one + 40*24, true) == 1);
static_assert(safe_ticks(8, day_one, day_one + 3*24, false) == 2);
static_assert(safe_ticks(8, day_one, day_one + 30*24, true) == 8);

// Read-only diagnostics for the isolated CPU lab. Never return RNG data to an
// Advance caller. Publish only at the paused handover after the policy exits.
struct LabCalendar {
    // A generation-bearing ID is meaningful only inside its current pool.
    // Track the free list and the occupied slots separately. No pointers or
    // objects survive a sample. No game methods are called by this probe.
    static constexpr Pool tracked[] = {Fleet, Ship, Template};
    struct Slots { u32 capacity, live, head, next, high; u64 free_order, occupied; };
    struct Change { u32 day, pool, before, after; };
    static constexpr unsigned limit=16384;
    u32 previous[3][limit], capacity[3], changes;
    Change events[limit];
    Slots series[361][3];
    bool complete=false;
    struct RngPhase { u32 updates, checks, update_calls, check_calls; } phase[360];
    // Simulation-only observations. Neither array is published during play.
    struct Draws { u32 day,tick,before,delta; } draws[8192];
    struct Engagement { u32 day,fleet,system; } fighting[65536];
    u32 draw_count=0, engagement_count=0;
    u64 durability[361]{};
    bool single_step=false;
    u32 first_rng;
    void slots(unsigned day) {
        if (!complete) return;
        u64 health=14695981039346656037ull;
        Tables t;
        for (unsigned k=0;k<3;++k) {
            auto pool=tracked[k];
            auto db=global(pools[pool].rva);
            auto tab=t.table(pool);
            if (!tab.entries || tab.count>limit) { complete=false; return; }
            auto head=id(db,0x2c);
            auto& s=series[day][k];
            s={tab.count,0,head,head<tab.count?id(tab.entries,head*16):empty,id(db,0x24),0,0};
            for (u32 i=0;i<std::max(tab.count,capacity[k]);++i) {
                auto entry=tab.entries+i*16;
                auto p=i<tab.count ? ptr(entry,8) : 0;
                auto ref=id(p,pools[pool].ref);
                if (p) {
                    if (ref==empty || (ref&0xffffff)!=i) { complete=false; return; }
                    if (single_step && pool==Fleet && in_combat(p)) {
                        if (engagement_count==std::size(fighting)) { complete=false; return; }
                        fighting[engagement_count++]={day,ref,id(p,0x5a8)};
                    }
                    if (single_step && pool==Ship) {
                        // Same three fixed-point hull, shield and armor fields
                        // used in Snapshot. Keep only an offline checksum.
                        health=(health^ref)*1099511628211ull;
                        for (u32 offset: {0xb00u,0xb08u,0xb10u})
                            health=(health^ptr(p,offset))*1099511628211ull;
                    }
                    ++s.live;
                    s.occupied=(s.occupied^ref)*1099511628211ull+1;
                } else if (i<tab.count) {
                    s.free_order=((s.free_order^i)*1099511628211ull^ptr(entry))*1099511628211ull;
                }
                auto old=i<capacity[k] ? previous[k][i] : empty;
                if (day && ref!=old) {
                    if (changes==limit) { complete=false; return; }
                    events[changes++]={day,k,old,ref};
                }
                previous[k][i]=ref;
            }
            capacity[k]=tab.count;
        }
        durability[day]=health;
    }
    void begin() {
        used=changes=draw_count=engagement_count=0;
        complete=true;
        std::memset(capacity,0,sizeof capacity);
        std::memset(phase,0,sizeof phase);
        first_rng=id(base,0x33660d8);
        slots(0);
    }
    void delta(u32 before,bool tick) {
        if (used>=360) return;
        auto& p=phase[used];
        if (single_step) ++(tick?p.check_calls:p.update_calls);
        u32 d=id(base,0x33660d8)-before;
        (tick?p.checks:p.updates)+=d;
        if (single_step && d) {
            if (draw_count==std::size(draws)) { complete=false; return; }
            draws[draw_count++]={used+1,u32(tick),before,d};
        }
    }
    struct Point { int raw; u32 count, seed, cpu; };
    Point days[360];
    u64 update_ticks=0, check_ticks=0;
    static u64 counter() {
        LARGE_INTEGER n{};
        QueryPerformanceCounter(&n);
        return u64(n.QuadPart);
    }
    unsigned used = 0;
    std::atomic<bool> enabled{false};
    void sample(int now) {
        if (enabled && used < std::size(days)) {
            auto pair = load<u64>(base + 0x33660d8);
            days[used++] = {now, u32(pair), u32(pair >> 32), GetCurrentProcessorNumber()};
            slots(used);
        }
    }
    void emit(JsonWriter& out) {
        // Separate host placement evidence from deterministic simulation data.
        out.number("pump_tid", main_tid.load());
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        out.number("qpc_hz", freq.QuadPart);
        out.number("update_ticks", update_ticks);
        out.number("check_ticks", check_ticks);
        out.flag("pool_trace_complete",complete);
        if (single_step) {
            out.flag("single_step",true);
            out.arr("random_calls");
            for (u32 i=0;i<draw_count;++i) {
                auto& x=draws[i];
                out.arr(); out.number({},x.day); out.number({},x.tick);
                out.number({},x.before); out.number({},x.delta); out.end_arr();
            }
            out.end_arr();
            out.arr("engagements");
            for (u32 i=0;i<engagement_count;++i) {
                auto& x=fighting[i];
                out.arr(); out.number({},x.day); out.number({},x.fleet);
                out.number({},x.system); out.end_arr();
            }
            out.end_arr();
            out.arr("durability");
            for (unsigned i=0;complete && i<=used;++i) out.number({},durability[i]);
            out.end_arr();
            out.arr("frame_calls");
            for (unsigned i=0;i<used;++i) {
                out.arr(); out.number({},phase[i].update_calls);
                out.number({},phase[i].check_calls); out.end_arr();
            }
            out.end_arr();
        }
        out.arr("pool_days");
        for (unsigned i=0;complete && i<=used;++i) {
            out.arr();
            for (const auto& s:series[i]) {
                out.arr();
                out.number({},s.capacity); out.number({},s.live); out.number({},s.head);
                out.number({},s.next); out.number({},s.high);
                out.number({},s.free_order); out.number({},s.occupied);
                out.end_arr();
            }
            out.end_arr();
        }
        out.end_arr();
        out.arr("pool_changes");
        for (unsigned i=0;i<changes;++i) {
            const auto& e=events[i];
            out.arr(); out.number({},e.day); out.number({},e.pool);
            out.number({},e.before); out.number({},e.after); out.end_arr();
        }
        out.end_arr();
        out.number("initial_rng_count",first_rng);
        out.arr("rng_phases");
        for (unsigned i=0;i<used;++i) {
            auto& p=phase[i];
            u32 d=days[i].count-(i?days[i-1].count:first_rng);
            out.arr(); out.number({},p.updates); out.number({},p.checks);
            out.number({},u32(d-p.updates-p.checks)); out.end_arr();
        }
        out.end_arr();
        out.arr("day_cpu");
        for (unsigned i=0; i<used; ++i) out.number({},days[i].cpu);
        out.end_arr();
        out.arr("day_rng");
        for (unsigned i=0; i<used; ++i) {
            const auto& p = days[i];
            out.arr(); out.number({},p.raw); out.number({},p.count);
            out.number({},p.seed); out.end_arr();
        }
        out.end_arr();
    }
} lab_calendar;

// <QQQQIIBBH is 44 bytes on the wire. Read fields individually (no native padding).
struct Advance : JsonWriter {
    enum : u32 {
        OnEvent = 1, OnMonth = 2, OnResearch = 4, OnQueue = 8, OnFleet = 16,
        OnCombat = 32, PauseOnStop = 64, MaxDays = 128, Paused = 256
    };
    enum Phase { Starting, Running, Pausing } phase = Starting;
    Job& j;
    u64 game, app, db, c;
    u32 player, flags, hits = 0, busy = 0, finished = 0;
    int start_raw, target_raw, last_checked_raw, open_events = 0;
    int requested_ticks = 1, next_ticks = 0, max_day_jump = 0;
    Ids owned, stations, queues, fleets, peaceful, visible;
    Ids finished_queues, finished_fleets, combat, hostile;

    explicit Advance(Job& job) : JsonWriter{job.json}, j(job) {}

    bool bound() const {
        return game && app && db && game == global(0x3359b98) &&
               app == global(0x335a3d8) && db == global(pools[Country].rva);
    }
    bool stopped() const { return load<uint16_t>(app + 0x594) != 0; }
    bool event() const { return num(game, 0x18c) || byte(app, 0x595); }
    bool fighting() const {
        Tables t;
        for (auto r : rows(c, 0x3178, 32))
            if (in_combat(t.get(Fleet, id(r, 8)))) return true;
        return false;
    }
    int next_turn(int now) {
        if (requested_ticks == 1) return Yield;
        next_ticks = safe_ticks(requested_ticks, now, target_raw, flags & OnMonth);
        if (next_ticks > 1 && (event() || fighting())) next_ticks = 1;
        return Yield;
    }
    int apply_ticks() {
        int saved = num(base, ticks_per_turn);
        put(base + ticks_per_turn, next_ticks);
        if (!j.saved_ticks) j.saved_ticks = saved >= 1 && saved <= 64 ? saved : 1;
        return Yield;
    }
    void ownership() {
        owned.clear();
        for (auto r : rows(c, 0x3178, 32)) {
            auto fid = id(r, 8);
            if (fid != empty) owned.push_back(fid);
        }
        sorted(owned);
    }
    bool station(Tables& t, u32 fid, u64 f) {
        if (has(stations, fid)) return true;
        for (auto r : rows(f, 0x320, 4)) {
            if (id(r) == empty) continue;
            auto size = t.ship_size(id(t.get(Ship, id(r)), 0xa48));
            if (!size) break;
            auto kind = Snapshot::fleet_kind(string_at(size + 0x20, true));
            return kind == "station" || kind == "starbase";
        }
        return false;
    }
    void contacts(Tables& t, Ids& found) {
        each_id(c, 0x1f78, [&](u32 fid) {
            if (has(owned, fid) || has(visible, fid)) return;
            auto f = t.get(Fleet, fid);
            if (f && raw(f, 0x308) > 0) found.push_back(fid);
        });
        sorted(found);
    }
    void baseline(Tables& t) {
        if (flags & OnResearch) {
            for (u32 i = 0; i < std::size(areas); ++i)
                if (research_count(c, i) > 0) busy |= 1u << i;
        }
        if (!(flags & (OnQueue | OnFleet | OnCombat))) return;
        ownership();
        auto watch = [&](u32 qid) {
            if (num(t.get(Queue, qid), 0x2c) > 0) queues.push_back(qid);
        };
        if (flags & OnQueue) {
            each_id(c, 0x2b80, [&](u32 cid) {
                auto colony = t.get(Colony, cid);
                if (!colony || byte(colony, 0x10fc)) return;
                auto planet = t.get(Planet, id(colony, 0x10f8));
                if (id(planet, 0xe0) != cid) return;
                watch(id(planet, 0xe4));
                watch(id(colony, 0xc0));
            });
        }
        if (flags & (OnQueue | OnFleet)) {
            t.all(Starbase, [&](u32, u64 b) {
                auto fleet = t.station_fleet(b);
                if (id(fleet, 0x448) != player) return;
                if (flags & OnFleet) stations.push_back(id(fleet, 0x30));
                if (flags & OnQueue) {
                    watch(id(b, 0x880));
                    watch(id(b, 0x884));
                }
            });
            sorted(queues);
            sorted(stations);
        }
        if (flags & (OnFleet | OnCombat)) {
            for (auto fid : owned) {
                auto f = t.get(Fleet, fid);
                if (!f) continue;
                if ((flags & OnFleet) && ptr(f, 0x2c8) != global(0x3358200) &&
                    !station(t, fid, f)) fleets.push_back(fid);
                if ((flags & OnCombat) && !in_combat(f)) peaceful.push_back(fid);
            }
            if (flags & OnCombat) {
                contacts(t, hostile);
                visible.swap(hostile);
            }
        }
    }
    int daily(int now) {
        last_checked_raw = now;
        if (cpu_lab) lab_calendar.sample(now);
        if ((flags & OnMonth) && ((now - day_one) / 24) % 30 == 0) hits |= OnMonth;
        if (!(flags & (OnResearch | OnQueue | OnFleet | OnCombat))) return 0;
        // Pools may grow between frames. Keep only full generation-bearing IDs.
        Tables t;
        if (t.get(Country, player) != c) return Memory;
        if (busy) {
            for (u32 i = 0; i < std::size(areas); ++i)
                if ((busy & (1u << i)) && !research_count(c, i)) finished |= 1u << i;
            if (finished) hits |= OnResearch;
        }
        for (auto qid : queues) {
            auto q = t.get(Queue, qid);
            if (q && !num(q, 0x2c)) finished_queues.push_back(qid);
        }
        if (!finished_queues.empty()) hits |= OnQueue;
        if (!fleets.empty() || (flags & OnCombat)) ownership();
        for (auto fid : fleets) {
            auto f = t.get(Fleet, fid);
            if (f && has(owned, fid) && ptr(f, 0x2c8) == global(0x3358200))
                finished_fleets.push_back(fid);
        }
        if (!finished_fleets.empty()) hits |= OnFleet;
        if (flags & OnCombat) {
            for (auto fid : peaceful)
                if (in_combat(t.get(Fleet, fid)) && has(owned, fid)) combat.push_back(fid);
            contacts(t, hostile);
            if (!combat.empty() || !hostile.empty()) hits |= OnCombat;
        }
        return 0;
    }
    int reply() {
        int now = num(game, 0xc0);
        obj();
        date("date", now);
        number("raw", now);
        number("days_advanced", (now - start_raw) / 24);
        number("max_day_jump", max_day_jump);
        number("speed", num(app, 0x590));
        flag("paused", byte(app, 0x594));
        flag("locked", byte(app, 0x595));
        arr("triggers");
        constexpr Text names[] = {"event", "month", "idle_research", "idle_queue",
                                  "idle_fleet", "combat", "", "max_days", "paused"};
        for (u32 i = 0; i < std::size(names); ++i)
            if (hits & (1u << i)) str({}, names[i]);
        end_arr();
        obj("details");
        number("open_events", open_events);
        arr("finished_research");
        for (u32 i = 0; i < std::size(areas); ++i)
            if (finished & (1u << i)) str({}, areas[i]);
        end_arr();
        auto list = [&](Text k, const Ids& values) {
            arr(k);
            for (auto v : values) number({}, v);
            end_arr();
        };
        list("finished_queues", finished_queues);
        list("finished_fleets", finished_fleets);
        list("new_combat_fleets", combat);
        list("new_hostile_fleets", hostile);
        end_obj();
        end_obj();
        if (out.size() > max_bytes) return Limit;
        j.used = u32(out.size());
        return 0;
    }
    int stop() {
        open_events = num(game, 0x18c);
        if ((flags & PauseOnStop) && !stopped()) {
            phase = Pausing;
            call<void>(0x11c8110);
            return Yield;
        }
        return reply();
    }
    int start(Batch& b) {
        if (j.size != 44) return Invalid;
        game = j.next<u64>();
        app = j.next<u64>();
        db = j.next<u64>();
        c = j.next<u64>();
        auto days = j.next<u32>();
        flags = j.next<u32>();
        auto speed = j.next<u8>();
        requested_ticks = std::clamp<int>(j.next<u8>(), 1, 8); // legacy padding = 0
        if (j.next<uint16_t>() || !days || days > 3600 ||
            flags > 0x7f || (speed > 4 && speed != 0xff)) return Invalid;
        if (!bound() || !c) return Memory;
        if (bound_world.country && c != bound_world.country) return Memory;
        player = id(c, 0x20);
        if (b.get(Country, player) != c || ptr(c, 0x1ab0) != c) return Memory;
        last_checked_raw = start_raw = num(game, 0xc0);
        int current = num(app, 0x590);
        if (start_raw < day_one || (start_raw - day_one) % 24 ||
            start_raw > INT32_MAX - 24 * int(days) || current < 0 || current > 5 ||
            byte(app, 0x594) > 1 || byte(app, 0x595) > 1) return Invalid;
        target_raw = start_raw + 24 * int(days);
        out.reserve(512);
        if ((flags & OnEvent) && event()) {
            hits = OnEvent;
            return stop();
        }
        if (speed != 0xff && speed != current) {
            bool up = speed > current;
            b.dtor = 0x1c9520;
            for (int n = std::abs(speed - current); n; --n) {
                if (GetTickCount64() >= j.deadline) return Timeout;
                if (!b.create(up ? 0xa4a110 : 0xa4a150, up ? 0x259da78 : 0x259db30))
                    return Memory;
                if (!call<u8>(0x1c9600, b.cmd, nullptr)) { b.cleanup(); continue; }
                if (GetTickCount64() >= j.deadline) return Timeout;
                auto cmd = b.cmd;
                b.cmd = 0; // PostCommand takes ownership.
                call<void>(0x690730, cmd, 0);
            }
        }
        baseline(b);
        if (GetTickCount64() >= j.deadline) return Timeout;
        if (byte(app, 0x594) == 1 && !byte(app, 0x595)) call<void>(0x11c8110);
        phase = Running;
        return next_turn(start_raw);
    }
    int step() {
        if (GetTickCount64() >= j.deadline) {
            if (phase == Running && bound() && !stopped()) call<void>(0x11c8110);
            return Timeout;
        }
        if (!bound()) return Memory;
        int now = num(game, 0xc0);
        max_day_jump = std::max(max_day_jump, (now - last_checked_raw) / 24);
        if (phase == Pausing) {
            last_checked_raw = now;
            return stopped() ? reply() : Yield;
        }
        if ((flags & OnEvent) && event()) hits |= OnEvent;
        if (now > start_raw && byte(app, 0x594)) hits |= Paused;
        if (now >= target_raw) hits |= MaxDays;
        if (now != last_checked_raw && now > start_raw) {
            if (int rc = daily(now)) return rc;
        }
        return hits ? stop() : next_turn(now);
    }
};

// Count subsequent, outermost pump boundaries only. Never spin inside a
// callback or equate an empty queue with successful execution of a command.
int Drain::step() {
    auto app = ptr(global(0x335a3d0), 0x140);
    auto s = ptr(app) == base + 0x2531000 ? ptr(app, 0x450) : 0;
    auto b = ptr(s, 0x60);
    if (!s || !b) return Yield;
    if (session && (s != session || b != backend)) return Timeout;
    executions = raw(s, 0x8d8);
    auto vt = ptr(b);
    bool mode2 = vt == base + 0x2775978;
    supported = mode2 || vt == base + 0x2775a80;
    bool ready = supported && !byte(s, 0xa13);
    // Ordinary posts use lock xadd at RVA 0x1caec67 in mode 2.
    if (ready) sequence = id(b, mode2 ? 0x120 : 0x130);
    if (!session) {
        session = s;
        backend = b;
        return Yield;
    }
    if (++frames < minimum) return Yield;
    if (!supported) return 0;
    // Both backends use B+0xb0 and return B+0x98 via vtable slot +0x98.
    auto busy = [&] { verifying_gap = false; return Yield; };
    if (!ready || num(b, 0xc4) || num(b, 0xac) || byte(s, 0xa0b)) return busy();
    if (!mode2) return ptr(b, 0x128) ? Yield : 0;
    auto receivers = rows(base, 0x2ada9b0, 8);
    if (receivers.count != id(base, 0x2ada9bc)) return busy();
    for (auto slot : receivers)
        if (ptr(ptr(slot), 0x118)) return busy();
    return settled(sequence, executions) ? 0 : Yield;
}

void Drain::reply(std::string& out, bool drained) const {
    JsonWriter w{out};
    w.obj();
    w.flag("drained", drained);
    w.flag("supported", !drained || supported);
    w.flag("idle", drained && supported);
    w.number("frames", frames.load());
    w.number("execution_count", executions.load());
    w.number("next_sequence", drained && !supported ? 0u : sequence.load());
    w.end_obj();
}

// Only the main pump touches world pointers. Advance and Drain live in their
// respective Jobs and are retired before the pipe publishes LoadSave.
u64 reload_started;
constexpr u64 idler_table = 0x259dca0, render_slot = 0x130 / 8;

bool current_world(World& w, unsigned* reason = nullptr) {
    auto blocked = [reason](unsigned bit) {
        if (reason) *reason = bit;
        return false;
    };
    if (global(0x335a378)) return blocked(1);
    if (byte(base, 0x335a380)) return blocked(2);
    if (global(0x335a3b8)) return blocked(4);
    w = {global(0x335a370), global(0x3359b98), global(0x335a3d8), 0,
         global(pools[Country].rva), 0};
    if (!w.game || !w.idler || !w.db || global(0x335a3d0) != w.idler ||
        ptr(w.idler) != base + idler_table || ptr(w.game) != base + 0x2537ff0) return blocked(8);
    w.app = ptr(w.idler, 0x140);
    if (ptr(w.app) != base + 0x2531000 || ptr(w.app, 8) != w.idler) return blocked(16);
    if (byte(w.app, 0x10)) return blocked(32);
    if (ptr(w.app, 0xb8)) return blocked(64);
    if (byte(w.idler, 0x5d0)) return blocked(128);
    if (ptr(w.idler, 0xf70)) return blocked(256);
    return true;
}

// 4.6.2 CInGameIdler. Keep RTTI, the outer device check and event pump.
SRWLOCK queue_lock = SRWLOCK_INIT;
CONDITION_VARIABLE work_ready = CONDITION_VARIABLE_INIT;
std::atomic<Job*> pending{};
// Enable.FrameSmoothing (5017). At 2e83dc it asks for more frames during a
// tick if the last present is old. Without a present this keeps firing.
constexpr u32 smoothing = 0x2a35840;
u8 saved_smoothing;
u64 sim_vtable[55]{};
std::atomic<u64> render_owner{}, skipped_draws{};
std::atomic<u64> simulation_steps{};
void simulation_frame(u64 idler, bool update);

void skip_draw(u64 idler, bool frame) {
    if (render_owner.load() == idler) {
        ++skipped_draws;
        // A paused client can spend seconds between commands. Wake on incoming
        // work, with a bounded wait to keep the window responsive.
        if (GetCurrentThreadId() == main_tid && byte(idler, 0x594) && !pending) {
            AcquireSRWLockExclusive(&queue_lock);
            if (!pending) SleepConditionVariableSRW(&work_ready, &queue_lock, 16, 0);
            ReleaseSRWLockExclusive(&queue_lock);
        }
        return;
    }
    reinterpret_cast<void (*)(u64, bool)>(base + 0xa3b140)(idler, frame);
}

int restore_draw() {
    lab_calendar.enabled = false;
    auto owner = render_owner.exchange(0);
    if (!owner) return 0;
    put(base + smoothing, saved_smoothing);
    return guarded([](void* p) -> int {
        if (u64(p) != global(0x335a3d8)) return Memory;
        auto old = InterlockedCompareExchangePointer(static_cast<void**>(p),
            (void*)(base + idler_table), sim_vtable + 1);
        return old == sim_vtable + 1 ? 0 : Memory;
    }, (void*)owner);
}

// Only sample the default heap at paused handovers. No working-set trimming
// or rewriting live pages. Keep allocated and committed bytes separate.
void lab_heap(JsonWriter& out, Text allocated, Text committed) {
    HEAP_SUMMARY summary{};
    summary.cb = sizeof summary;
    if (HeapSummary(GetProcessHeap(), 0, &summary)) {
        out.number(allocated, summary.cbAllocated);
        out.number(committed, summary.cbCommitted);
    }
}

int render_mode(Job& j, JsonWriter& out) {
    if (j.size != 33) return Invalid;
    auto game = j.next<u64>(), idler = j.next<u64>(), db = j.next<u64>(), country = j.next<u64>();
    auto skip = j.next<u8>();
    const bool single_step=cpu_lab && skip==7;
    if (single_step) skip=3;
    if ((skip != 0 && skip != 1 && skip != 3) ||
        !game || !idler || !db || !country || game != global(0x3359b98) ||
        idler != global(0x335a3d8) || db != global(pools[Country].rva) ||
        (bound_world.country && country != bound_world.country) ||
        country != Tables{}.get(Country, 0)) return Invalid;
    if (skip) {
        World w;
        if (render_owner || !current_world(w) || load<uint16_t>(idler + 0x594) != 1 ||
            byte(base, smoothing) > 1 ||
            (skip == 3 && ptr(base + idler_table, 0x58) != base + 0x3cfb90) ||
            (ptr(base + idler_table, 0x130) != base + 0xa3b140
#ifndef BRIDGE_HOST_TEST
             && !(cpu_lab && headless::owns_render_slot(ptr(base + idler_table, 0x130)))
#endif
            ) ||
            ptr(base + idler_table, 0x110) != base + 0xa388c0 ||
            ptr(base + idler_table, 0xa8) != base + 0x3d0e00) return Invalid;
        if (skip == 3) {
            if (cpu_lab) lab_heap(out, "load_allocated", "load_committed");
            // At the paused handover, release reusable LFH caches left by loading.
            HEAP_OPTIMIZE_RESOURCES_INFORMATION info{HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
            out.flag("heap_optimized", HeapSetInformation(nullptr, HeapOptimizeResources, &info, sizeof info));
            if (cpu_lab) lab_heap(out, "start_allocated", "start_committed");
        }
        if (!sim_vtable[1]) {
            std::memcpy(sim_vtable, (void*)(base + idler_table - 8), sizeof sim_vtable);
            sim_vtable[1 + render_slot] = u64(skip_draw);
        }
        sim_vtable[1 + 0x58 / 8] = skip == 3 ? u64(simulation_frame) : ptr(base + idler_table, 0x58);
        simulation_steps = 0;
        skipped_draws = 0;
        auto old = InterlockedCompareExchangePointer((void**)idler,
            sim_vtable + 1, (void*)(base + idler_table));
        if (u64(old) != base + idler_table) return Memory;
        saved_smoothing = byte(base, smoothing);
        put(base + smoothing, u8(0));
        render_owner = idler;
        if (cpu_lab && skip == 3) {
            lab_calendar.single_step=single_step;
            lab_calendar.begin();
            lab_calendar.update_ticks = lab_calendar.check_ticks = 0;
            lab_calendar.enabled = true;
        }
    } else {
        const bool sim_loop = cpu_lab && render_owner == idler &&
            sim_vtable[1 + 0x58 / 8] == u64(simulation_frame);
        if (int rc = restore_draw()) return rc;
        if (sim_loop && load<uint16_t>(idler + 0x594) == 1) {
            lab_heap(out, "settled_allocated", "settled_committed");
            lab_calendar.emit(out);
        }
    }
    out.flag("skip_render", skip);
    if (cpu_lab && skip) out.number("busy_frames", j.busy_frames);
    out.number("skipped_draws", skipped_draws.load());
    out.number("simulation_steps", simulation_steps.load());
    return 0;
}

// Only the isolated CPU lab can request this experiment. Addresses never leave
// this process and never authorize a read in a subsequent generation.
// 4.6.2 only. The save reader links a ship's section at db6b72 and
// back-links the two child types at 735f4f and 7360fa. Keep addresses
// private and use them after rebind only to classify busy heap entries.
struct ShipStudy {
    struct Entry { u64 object, link; u32 kind; };
    struct Hull { u64 ship, data; u32 handle, size; };
    std::vector<Entry> nodes;
    std::vector<Hull> ships;
    static constexpr u32 vt[] = {0x2581e88,0x25819d8,0x2581950};
    static constexpr u32 back[] = {0x80,0x60,0x18};
    static constexpr u32 bytes[] = {136,208,48};
    u32 counts[3]{}, retained[3]{}, bad=0, inactive=0, duplicates=0;
    static bool linked(const Entry& e) {
        return ptr(e.object)==base+vt[e.kind] &&
            (e.kind ? ptr(e.object,back[e.kind]) : id(e.object,back[0]))==e.link;
    }
    static bool valid_vec(u64 p, u32 limit) {
        return id(p,12)<=id(p,8) && id(p,8)<=limit && (!id(p,12) || ptr(p));
    }
    bool capture(JsonWriter& out) {
        nodes.clear(); ships.clear();
        bad=inactive=duplicates=0;
        std::fill_n(counts,3,0);
        std::fill_n(retained,3,0);
        Tables t;
        t.all(Ship,[&](u32 handle,u64 ship) {
            if (!valid_vec(ship+0xa70,128)) { ++bad; return; }
            Hull h{ship,ptr(ship,0xa70),handle,id(ship,0xa7c)};
            if (h.size) ships.push_back(h);
            for (u32 i=0;i<h.size;++i) {
                auto p=ptr(h.data,i*8);
                if (!p || !linked({p,handle,0})) { ++bad; continue; }
                if (byte(p,8)!=1) ++inactive;
                nodes.push_back({p,handle,0}); ++counts[0];
                for (unsigned k=1;k<=2;++k) {
                    u64 vec=p+(k==1?0x58:0x70);
                    if (!valid_vec(vec,256)) { ++bad; continue; }
                    for (u32 j=0;j<id(vec,12);++j) {
                        auto child=ptr(ptr(vec),j*8);
                        if (!child || !linked({child,p,k})) { ++bad; continue; }
                        nodes.push_back({child,p,k}); ++counts[k];
                    }
                }
            }
        });
        std::sort(nodes.begin(),nodes.end(),[](auto a,auto b){return a.object<b.object;});
        for (size_t i=1;i<nodes.size();++i)
            duplicates+=nodes[i-1].object==nodes[i].object;
        out.number("ship_hulls",ships.size());
        out.number("ship_bad",bad); out.number("ship_inactive",inactive);
        out.number("ship_duplicates",duplicates);
        out.number("sections",counts[0]); out.number("weapons",counts[1]);
        out.number("aux_parts",counts[2]);
        return !bad && !inactive && !duplicates;
    }
    int retire(Tables& t,JsonWriter& out) {
        // Only the old paused world, before queuing the verified replacement.
        // Check the full graph and every full-generation lookup before mutation.
        if (bad || inactive || duplicates || global(vt[0])!=base+0x735af0 ||
            global(vt[1])!=base+0x72a2c0 || global(vt[2])!=base+0x28d120 ||
            byte(base,0xdb852b)!=0xe8 || id(base,0xdb852c)!=u32(0x7366c0-0xdb8530)) return Invalid;
        for (auto& h:ships) {
            if (t.get(Ship,h.handle)!=h.ship || ptr(h.ship,0xa70)!=h.data ||
                id(h.ship,0xa7c)!=h.size) return Invalid;
        }
        for (auto& n:nodes) if (!linked(n)) return Invalid;
        HEAP_SUMMARY before{}, after{};
        before.cb=after.cb=sizeof before;
        auto rng=global(0x33660d8);
        if (!HeapSummary(GetProcessHeap(),0,&before)) return Memory;
        // Match the native refit loop db8520..db8552. It first disposes
        // children via 7366c0, then deletes the section and resets length.
        // The ship retains its own vector and releases it during teardown.
        for (auto& h:ships) {
            for (u32 i=0;i<h.size;++i) {
                auto section=ptr(h.data,i*8);
                call<void>(0x7366c0,section);
                call<void>(0x735af0,section,1);
                put(h.data+8*i,u64(0));
            }
            put(h.ship+0xa7c,u32(0));
        }
        if (global(0x33660d8)!=rng || !HeapSummary(GetProcessHeap(),0,&after)) return Memory;
        out.number("ship_retired",counts[0]);
        out.number("ship_released_bytes",i64(before.cbAllocated)-i64(after.cbAllocated));
        return 0;
    }
    void observe(u64 p,u32 size) {
        if (size!=bytes[0] && size!=bytes[1] && size!=bytes[2]) return;
        auto i=std::lower_bound(nodes.begin(),nodes.end(),p,
            [](const Entry& a,u64 b){return a.object<b;});
        if (i!=nodes.end() && i->object==p && size==bytes[i->kind] && linked(*i))
            ++retained[i->kind];
    }
} lab_ships;

struct CountryOwners {
    struct Owner { u64 country, object, arrays[3]; u32 handle; };
    static constexpr u32 offsets[] = {0x590,0x5a8,0x5f8};
    Owner old[512]{};
    u32 count=0, mode=0, tables=0, defaults=0;
    u32 survived=0, retained=0, attached=0, current=0;
    bool matches(u64 p, Owner& o) {
        if (ptr(p)!=base+0x25bf310 || ptr(p,0x320)!=o.country || id(p,0x3a0)!=o.handle) return false;
        for (unsigned k=0;k<3;++k) if (ptr(p,offsets[k])!=o.arrays[k]) return false;
        return true;
    }
    int capture(World& w, JsonWriter& out) {
        auto dummy=global(0x3358df8);
        if (!dummy || ptr(dummy)!=base+0x252dc88 || global(0x258c188)!=base+0x7ab690 ||
            global(0x25bf310)!=base+0xc80fe0 || global(0x25bf398)!=base+0x1c9600 ||
            global(0x252dd10)!=base+0x16e4b0 || load<uint16_t>(w.idler+0x594)!=1) return Invalid;
        bool ok=true;
        Tables t;
        t.all(Country,[&](u32 handle,u64 c) {
            auto p=ptr(c,0x1fa8);
            if (p==dummy) { ++defaults; return; }
            if (!p || ptr(c)!=base+0x258c188 || count>=std::size(old)) { ok=false; return; }
            for (u32 i=0;i<count;++i) if (old[i].object==p) {ok=false;return;}
            Owner& o=old[count++];
            o.country=c; o.handle=handle; o.object=p;
            for (unsigned k=0;k<3;++k) {
                auto off=offsets[k];
                o.arrays[k]=ptr(p,off);
                if (o.arrays[k] && id(p,off+8)==284 && id(p,off+12)==284) ++tables;
            }
            if (!matches(p,o)) ok=false;
        });
        out.number("owners",count);
        out.number("defaults",defaults);
        out.number("arrays",tables);
        out.flag("owner_links",ok);
        out.number("owner_mode",mode);
        if (mode>=6 && !lab_ships.capture(out) && mode!=6) return Invalid;
        if (mode&1) {
            // Country+0x18's explicit shutdown (7b5119..7b5151) owns this
            // slot. Match only its virtual delete + sentinel reset. Never
            // invoke the wider shutdown routine on a still-live country.
            if (!ok || !count || !ptr(w.idler,0x1080) || byte(ptr(w.idler,0x1080),0x68) ||
                t.get(Country,0)!=call<u64>(0x303740,w.game)) return Invalid;
            auto rng=global(0x33660d8);
            HEAP_SUMMARY before{}, after{};
            before.cb=after.cb=sizeof(HEAP_SUMMARY);
            // Reject a stale last entry before retiring the first component.
            for (u32 i=0;i<count;++i) {
                auto& o=old[i];
                if (t.get(Country,o.handle)!=o.country || ptr(o.country,0x1fa8)!=o.object ||
                    !matches(o.object,o)) return Invalid;
            }
            if (mode==9) {
                if (int rc=lab_ships.retire(t,out)) return rc;
            }
            if (!HeapSummary(GetProcessHeap(),0,&before)) return Memory;
            for (u32 i=0;i<count;++i) {
                auto& o=old[i];
                call<void>(0xc80fe0,o.object,1);
                put(o.country+0x1fa8,dummy);
            }
            if (!HeapSummary(GetProcessHeap(),0,&after) || global(0x33660d8)!=rng) return Invalid;
            out.number("released_bytes",i64(before.cbAllocated)-i64(after.cbAllocated));
            out.number("retired",count);
            out.flag("rng_unchanged",true);
        }
        return 0;
    }
    int walk() {
        PROCESS_HEAP_ENTRY e{};
        while (HeapWalk(GetProcessHeap(),&e)) {
            if (!(e.wFlags&PROCESS_HEAP_ENTRY_BUSY) ||
                (e.wFlags&(PROCESS_HEAP_REGION|PROCESS_HEAP_UNCOMMITTED_RANGE))) continue;
            if (mode>=6) lab_ships.observe(u64(e.lpData),e.cbData);
            if (e.cbData!=0x618 && e.cbData!=9088) continue;
            u64 p=u64(e.lpData);
            for (u32 i=0;i<count;++i) {
                auto& o=old[i];
                if (e.cbData==0x618 && p==o.object && matches(p,o)) ++survived;
                if (e.cbData==9088) for (auto a:o.arrays)
                    if (p==a && ptr(p)==p+8 && ptr(p,16)==0x1b0000001bull) ++retained;
            }
        }
        return GetLastError()==ERROR_NO_MORE_ITEMS ? 0 : Memory;
    }
    int finish(JsonWriter& out) {
        Tables t;
        t.all(Country,[&](u32,u64 c) {
            auto p=ptr(c,0x1fa8);
            if (ptr(p)!=base+0x25bf310) return;
            ++current;
            for (u32 i=0;i<count;++i) if (p==old[i].object) ++attached;
        });
        out.number("owners_now",current);
        out.number("reused_owner_addresses",attached);
        if (mode&2) {
            auto heap=GetProcessHeap();
            if (!HeapLock(heap)) return Memory;
            int rc=guarded([](void* p){return static_cast<CountryOwners*>(p)->walk();},this);
            if (!HeapUnlock(heap) || rc) return Memory;
            out.number("same_owner_blocks",survived);
            out.number("same_array_addresses",retained);
            if (mode>=6) {
                out.number("same_sections",lab_ships.retained[0]);
                out.number("same_weapons",lab_ships.retained[1]);
                out.number("same_aux_parts",lab_ships.retained[2]);
            }
        }
        mode=0;
        return 0;
    }
} lab_owners;

int load_save(Job& j, JsonWriter& out) {
    constexpr u32 prefix_size=1+5*sizeof(u64);
    auto start=j.lab_load ? prefix_size : 0;
    if (j.size<=start) return Invalid;
    Text path(reinterpret_cast<char*>(j.code)+start, j.size-start);
    constexpr Text prefix = "save games/native/";
    if (!path.starts_with(prefix) || !path.ends_with(".sav") ||
        path.substr(prefix.size()).find_first_of("/\\:\0", 0, 4) != Text::npos) return Invalid;
    if (int rc = restore_draw()) return rc;
    put(base + ticks_per_turn, 1);
    World old;
    if (!current_world(old)) return Invalid;
    lab_owners.mode=0;
    if (j.lab_load) {
        if (!cpu_lab || !wcsstr(GetCommandLineW(), L"\\work\\native\\runs\\") ||
            !wcsstr(GetCommandLineW(),L"-dx11")) return Invalid;
        lab_owners={};
        auto mode=j.next<u8>();
        if (!mode || (mode>4 && mode!=6 && mode!=9 && mode!=13) ||
            j.next<u64>()!=old.generation || j.next<u64>()!=old.game ||
            j.next<u64>()!=old.idler || j.next<u64>()!=old.db ||
            j.next<u64>()!=Tables{}.get(Country,0)) return Invalid;
        lab_owners.mode=mode;
        if (int rc=lab_owners.capture(old,out)) return rc;
    }
    out.number("old_generation", old.generation);
    if (cpu_lab) out.number("load_busy_frames", j.busy_frames);
    out.number("old_game", old.game);
    out.number("old_idler", old.idler);
    out.number("application", old.app);
    out.number("old_frame_counter", ptr(old.app, 0x420));

    // 0x122cf11: CString::assign(this, bytes, length). Arm the length
    // last. The 0xa388c0 loop calls 0xa369a0 and clears the request itself.
    auto assign = reinterpret_cast<void (*)(u64, const char*, u64)>(base + 0x1742f0);
    assign(old.idler + 0xf80, "", 0);
    put(old.idler + 0xfb0, u8(0));
    bound_world = old;
    reload_started = GetTickCount64();
    reloading = true;
    assign(old.idler + 0xf50, path.data(), path.size());
#ifndef BRIDGE_HOST_TEST
    if (cpu_lab) headless::reload_stage(1);
#endif
    return 0;
}

int waiting_world([[maybe_unused]] unsigned stage) {
#ifndef BRIDGE_HOST_TEST
    if (cpu_lab) headless::reload_stage(stage);
#endif
    return Yield;
}

// In the CPU lab a busy frame isn't a replacement world. Never read
// through retained pointers. Compare identities again on every valid pump.
bool stable_candidate(Job& j, const World& w, u64 frame, bool strict) {
    if (w != j.candidate || frame < (strict ? j.accepted_frame : j.first_frame)) {
        j.candidate = w;
        j.first_frame = j.accepted_frame = frame;
        j.valid_frames = 1;
        return false;
    }
    if (frame > j.accepted_frame) {
        j.accepted_frame = frame;
        ++j.valid_frames;
    }
    return frame - j.first_frame >= 2 && (!strict || j.valid_frames >= 3);
}

int rebind(Job& j, JsonWriter& out) {
    if (j.size != sizeof(u64) || load<u64>(u64(j.code)) != bound_world.generation)
        return Invalid;
    World w;
    if (global(0x335a370) <= bound_world.generation) {
        j.candidate = {};
        return waiting_world(2);
    }
    unsigned reason = 0;
    if (!current_world(w, &reason) || w.app != bound_world.app) {
#ifndef BRIDGE_HOST_TEST
        if (cpu_lab) headless::reload_block(reason);
#endif
        if (!cpu_lab || !reason || (reason & (8|16|256)) ||
            global(0x335a370) != j.candidate.generation ||
            global(0x3359b98) != j.candidate.game ||
            global(0x335a3d8) != j.candidate.idler ||
            global(pools[Country].rva) != j.candidate.db ||
            (w.app && w.app != j.candidate.app))
            j.candidate = {};
        return waiting_world(3);
    }
    // native_view.world supports single-player slot zero. Confirm it with
    // the game's local player accessor before accepting the new binding.
    w.country = Tables{}.get(Country, 0);
    if (!w.country || ptr(w.country, 0x1ab0) != w.country ||
        reinterpret_cast<u64 (*)(u64)>(base + 0x303740)(w.game) != w.country) {
        j.candidate = {};
        return waiting_world(4);
    }
    auto frame = ptr(w.app, 0x420);
    if (!stable_candidate(j, w, frame, cpu_lab))
        return waiting_world(j.valid_frames == 1 ? 5 : 6);
    out.number("generation", w.generation);
    out.number("game", w.game);
    out.number("idler", w.idler);
    out.number("app", w.app);
    out.number("db", w.db);
    out.number("country", w.country);
    out.flag("paused", byte(w.idler, 0x594));
    out.number("elapsed_ms", GetTickCount64() - reload_started);
    if (cpu_lab) out.number("valid_frames", j.valid_frames);
    if (lab_owners.mode) return lab_owners.finish(out);
    return 0;
}

// A bounded census of busy allocations on the default Windows heap. Scratch
// space is outside this heap. Never allocate, log or call game code under its lock.
struct HeapCensus {
    static constexpr u32 capacity = 1 << 23;
    u64 members[capacity];
    struct Bin { u64 bytes, count; u32 key; };
    Bin classes[8], sizes[33], tables[65536], exact[65536];
    Bin bigger[8192];
    unsigned unclassified_large = 0;
    // Full paused CPU census only. Keep addresses inside the scratch mapping.
    // The second walk uses the same heap lock as the first, so allocation
    // reuse cannot turn an old table pointer into a spurious live match.
    u64 batches[8192];
    u32 incoming[8192], batch_count, linked_vectors, direct_refs, unreferenced;
    struct Parent { u32 size, offset, vtable, count; };
    Parent parents_of_tables[128];
    u32 lookup_batch(u64 p) {
        u32 i=u32(((p>>4)*0x9e3779b97f4a7c15ull)>>51);
        while (batches[i] && batches[i]!=p) i=(i+1)&8191;
        return i;
    }
    int table_links() {
        if (!batch_count) return 0;
        // Classifications are already complete. Reuse the address index.
        std::memset(members,0,sizeof members);
        for (auto p : batches) if (p) {
            for (u32 k=8;k<9088;k+=32) {
                auto v=ptr(p,k);
                auto& entry=member(v);
                if (entry) return Invalid;
                entry=v|1;
            }
        }
        PROCESS_HEAP_ENTRY e{};
        u64 seen=0;
        while (HeapWalk(heap,&e)) {
            if (!(++seen&65535) && GetTickCount64()+1500>=deadline) return Timeout;
            if (!(e.wFlags&PROCESS_HEAP_ENTRY_BUSY) ||
                (e.wFlags&(PROCESS_HEAP_REGION|PROCESS_HEAP_UNCOMMITTED_RANGE))) continue;
            u64 p=u64(e.lpData);
            u32 n=e.cbData;
            if (n==216 && member(p)==(p|1)) ++linked_vectors;
            for (u64 k=0;k+8<=n;k+=8) {
                auto v=ptr(p,u32(k));
                if (!address_like(v) || (v&15)) continue;
                auto i=lookup_batch(v);
                if (!batches[i]) continue;
                ++incoming[i]; ++direct_refs;
                auto h=ptr(p)-base;
                u32 vt=h>=0x23fd000 && h<0x2a1c200 ? u32(h) : 0;
                for (auto& b: parents_of_tables) {
                    if (!b.count) b={n,u32(k),vt,0};
                    if (b.size==n && b.offset==k && b.vtable==vt) { ++b.count; break; }
                }
            }
        }
        if (GetLastError()!=ERROR_NO_MORE_ITEMS) return Memory;
        for (u32 i=0;i<8192;++i) if (batches[i] && !incoming[i]) ++unreferenced;
        return 0;
    }
    u64 unused, overhead, visited, deadline;
    const u64* selected;
    u32 selected_count;
    struct Slice { u32 size, matched, key, kind; u64 zero, image, pointer, text; };
    Slice large[4096];
    static constexpr u32 watched[]={216,416,688,40,32,288,48,33554816,18874368,15484560,10264320,4100616};
    struct Owner { u64 address; u32 family, offset; };
    u64 trigger_slots, effect_items, trigger_matched, effect_matched;
    u32 zero216, vector216, parents9088, aligned9088, script416[2], rooted416[2];
    u32 adjacent216[4][6];
    u32 self216, aux216, same216, table_batches, eligible_batches;
    u64 allocator216;
    struct StringKey { u64 fingerprint; u32 size, count; };
    StringKey* literals;
    u64 sources, repeated, repeated_once, collisions;
    void literal(u64 p, u32 n) {
        if (n<17 || n>4096) return;
        const char* s=(const char*)p;
        auto term=(const char*)std::memchr(s,0,n);
        if (!term || term-s<16 || n!=((u32(term-s)|15)+1)) return;
        u64 h=std::hash<Text>{}(Text(s,term-s));
        u32 i=u32(h)&(slots_count-1);
        for (int j=0;j<64;++j,i=(i+1)&(slots_count-1)) {
            auto& r=literals[i];
            if (r.count && (r.fingerprint!=h || r.size!=n)) continue;
            r.fingerprint=h;r.size=n;
            sources+=n;
            if (r.count) repeated+=n;
            if (r.count==1) repeated_once+=n;
            ++r.count;
            return;
        }
        ++collisions;
    }
    struct Details {
        u64 count, zero, image, possible, known, printable_words;
        u32 samples[96][6];
        struct Ref {u32 family,offset,count;};
        Ref refs[16384];
    } details[std::size(watched)];
    Owner* owners;
    u32 targets;
    static constexpr u32 slots_count=1<<22;
    Owner& slot_for(u64 p) {
        u32 k=u32(((p>>4)*0x9e3779b97f4a7c15ull)>>42);
        while (owners[k].address && (owners[k].address&~15ull)!=p)
            k=(k+1)&(slots_count-1);
        return owners[k];
    }
    void track(u64 p,u32 index) {
        if ((p&15) || targets>=slots_count*3/4) return;
        slot_for(p).address=p|index;
        ++targets;
        Details& d=details[index];
        ++d.count;
        u32 n=watched[index];
        auto before=d.zero;
        for (u32 k=0;k+8<=n;k+=8) {
            u64 w=ptr(p,k);
            u32 cat=5;
            if (!w) {++d.zero;cat=0;}
            else if (w-base<0x3400000) {++d.image;cat=1;}
            else if (address_like(w)) {
                if (member(w)&7) {++d.known;cat=2;}
                else {++d.possible;cat=3;}
            } else if (printable(w)) {++d.printable_words;cat=4;}
            if (k/8<96) ++d.samples[k/8][cat];
        }
        if (n==216 && d.zero-before==27) ++zero216;
    }
    int parents() {
        PROCESS_HEAP_ENTRY e{};
        u64 visited2=0;
        while (HeapWalk(heap,&e)) {
            if (!(++visited2&65535) && GetTickCount64()+3000>=deadline) return Timeout;
            if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY) ||
                (e.wFlags & (PROCESS_HEAP_REGION|PROCESS_HEAP_UNCOMMITTED_RANGE))) continue;
            u64 p=u64(e.lpData);
            u32 n=e.cbData;
            if (n<8) continue;
            if (n==9088) {
                ++table_batches;
                u32 good=0;
                for (u32 z=0;z<9088;z+=32) {
                    if (ptr(p,z)==p+z+8 && ptr(p,z+16)==0x1b0000001bull &&
                        ptr(p,z+24)-base<0x3400000 && address_like(ptr(p,z+8))) ++good;
                }
                if (good==284) ++eligible_batches;
            }
            u64 head=ptr(p);
            u32 family=head-base>=0x23fd000 && head-base<0x2a1c200 ? u32(head-base) : std::min<u32>(n,0xffffff);
            for (u64 k=0;k+8<=n;k+=8) {
                u64 w=ptr(p,u32(k));
                if (!address_like(w) || (w&15)) continue;
                auto& owner=slot_for(w);
                if (!owner.address || owner.family>=0x23fd000) continue;
                if ((owner.address&15)==0 && !owner.family) {
                    if (k+16<=n && ptr(p,u32(k+8))==0x1b0000001bull) ++vector216;
                    if (n==9088) {
                        ++parents9088;
                        if (k%32==8 && ptr(p,u32(k-8))==p+k) ++self216;
                        if (k%32==8 && ptr(p,u32(k+16))-base<0x3400000) {
                            u64 a=ptr(p,u32(k+16));
                            if (!allocator216) allocator216=a;
                            ++aux216;
                            if (a==allocator216) ++same216;
                        }
                        if (k%32==8) ++aligned9088;
                        for (u32 j=0;j<4;++j) {
                            u64 v=ptr(p,u32((k&~31ull)+j*8));
                            ++adjacent216[j][!v?0:v==0x1b0000001bull?1:v==27?2:
                                v-base<0x3400000?3:address_like(v)?4:5];
                        }
                    }
                }
                if ((owner.address&15)==1 && k==200 &&
                    (family==0x27679f0 || family==0x26a3600)) {
                    u32 t=family==0x26a3600;
                    ++script416[t];
                    if ((member(p)&7)==t+1) ++rooted416[t];
                }
                owner.family=family;
                owner.offset=n>65536 ? 0xffffffff : u32(k);
            }
        }
        if (GetLastError()!=ERROR_NO_MORE_ITEMS) return Memory;
        for (u32 i=0;i<slots_count;++i) {
            auto& row=owners[i];
            if (!row.address) continue;
            auto& d=details[row.address&15];
            auto k=((row.family*2654435761u)^row.offset*2654435789u)>>18;
            for (int probe=0;probe<256;++probe,k=(k+1)&16383) {
                auto& r=d.refs[k];
                if (!r.count || (r.family==row.family && r.offset==row.offset)) {
                    r.family=row.family; r.offset=row.offset; ++r.count; break;
                }
            }
        }
        return 0;
    }
    u32 large_count;
    Bin tails[8], field_bytes[2][8], node_sizes[2][65536];
    u64 node_count[2], node_total[2];
    u32 overlap(u64 p, u32 n) const {
        if (!selected_count || !n) return n;
        const auto end=selected+selected_count;
        auto it=std::lower_bound(selected,end,p & ~4095ull);
        u64 covered=0;
        while (it!=end && *it<p+n) {
            covered+=std::min<u64>(p+n,*it+4096)-std::max(p,*it);
            ++it;
        }
        return u32(covered);
    }

    static bool address_like(u64 w) {
        return w>=0x100000000 && w<(1ull<<47) && !(w&7);
    }
    static bool printable(u64 w) {
        return !(w&0x8080808080808080ull) &&
               !((w-0x2020202020202020ull)&0x8080808080808080ull);
    }
    void layout(u64 p,u32 n,u32 kind) {
        u32 which=kind-1, src=kind==1 ? 0x40 : 0x28;
        ++node_count[which]; node_total[which]+=n;
        auto& b=node_sizes[which][std::min<u32>(n,65535)];
        b.key=n; tally(b,n);
        for (u32 k=0; k+8<=n; k+=8) {
            u64 w=ptr(p,k);
            u32 field= k>=src && k<src+48 ? 0 :
                w==0 ? 1 : w-base<0x3400000 ? 2 :
                address_like(w) ? ((member(w)&7) ? 3 : 4) :
                printable(w) ? 5 : w==~0ull ? 6 : 7;
            tally(field_bytes[which][field],8);
        }
    }
    HANDLE heap;

    u64& member(u64 p) {
        u32 i = u32(((p >> 4) * 0x9e3779b97f4a7c15ull) >> 41);
        while (members[i] && (members[i] & ~7ull) != p) i = (i+1) & (capacity-1);
        return members[i];
    }
    int collect() {
        u64 tr = global(0x335a418), fx = global(0x3398c08);
        u64 slots = ptr(tr, 0x10), items = ptr(fx, 8);
        trigger_slots=slots; effect_items=items;
        u32 n = id(tr, 0x18), m = id(fx, 0x14), mask = id(tr, 0x1c);
        if (!slots || !items || !n || !m || mask > 0x7fffff || n > mask + 1 ||
            m > id(fx, 0x10) || u64(n)+m > capacity/3) return Invalid;
        auto mark = [&](u64 obj, u32 kind) {
            if (!obj || (obj & 7)) return;
            member(obj) = obj | kind;
            u64 s = obj + (kind == 1 ? 0x40 : 0x28);
            if (ptr(s, 40) > 15 && ptr(s, 40) < 65536 && !ptr(s, 8)) {
                u64 p = ptr(s, 16);
                if (p && !(p & 7)) member(p) = p | 3;
            }
        };
        u64 end = slots + 16ull * (mask + 1 + byte(tr, 0x20));
        u32 seen = 0;
        if (byte(end, 4) != 255) return Invalid;
        for (u64 p = slots; p < end; p += 16) {
            if (!byte(p, 4)) continue;
            if (++seen > n) return Invalid;
            mark(ptr(p, 8), 1);
        }
        if (seen != n) return Invalid;
        for (u32 i = 0; i < m; ++i) mark(ptr(items, 8*i), 2);
        return 0;
    }
    static void tally(Bin& b, u32 n) { b.bytes += n; ++b.count; }
    int walk() {
        PROCESS_HEAP_ENTRY e{};
        while (HeapWalk(heap, &e)) {
            if (!(++visited & 65535) && GetTickCount64()+1500 >= deadline) return Timeout;
            if (e.wFlags & (PROCESS_HEAP_REGION | PROCESS_HEAP_UNCOMMITTED_RANGE)) continue;
            overhead += e.cbOverhead;
            u32 n = e.cbData;
            u32 matched=overlap(u64(e.lpData),n);
            if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY)) { unused += matched; continue; }
            u64 p = u64(e.lpData), head = n >= 8 ? ptr(p) : 0;
            if (cpu_lab && !selected_count && n==9088) {
                bool tables_ok=true;
                for (u32 k=0;k<n;k+=32) {
                    if (ptr(p,k)!=p+k+8 || ptr(p,k+16)!=0x1b0000001bull ||
                        ptr(p,k+24)-base>=0x3400000 || !address_like(ptr(p,k+8))) {
                        tables_ok=false; break;
                    }
                }
                if (tables_ok) {
                    if (batch_count>=4096) return Limit;
                    batches[lookup_batch(p)]=p;
                    ++batch_count;
                }
            }
            u32 c = member(p) & 7;
            if (!selected_count && (c==1 || c==2)) layout(p,n,c);
            if (!matched) continue;
            if (p==trigger_slots) trigger_matched+=matched;
            if (p==effect_items) effect_matched+=matched;
            if (literals && c==3) literal(p,n);
            if (owners) {
                for (u32 i=0;i<std::size(watched);++i) if (n==watched[i]) {track(p,i);break;}
            }
            if (head-base >= 0x23fd000 && head-base < 0x2a1c200) {
                if (!c) c = 4;
                u32 rva = u32(head-base);
                u32 i = ((rva >> 3) * 2654435761u) >> 16;
                for (int probe = 0; probe < 128; ++probe, i = (i+1)&65535) {
                    Bin& b = tables[i];
                    if (!b.key || b.key == rva) { b.key = rva; tally(b, matched); break; }
                }
            } else if (!c && n >= 8 && n <= 65536 && head) {
                auto s = (const unsigned char*)p;
                u32 j = 0;
                while (j < n && s[j] >= 32 && s[j] <= 126) ++j;
                if (j >= 7 && j < n && !s[j]) c = 5;
                else if (head >= 0x10000 && head < (1ull << 47) && !(head & 7)) c = 6;
            }
            if (!c && !head && n >= 8) c = 7;
            tally(classes[c], matched);
            tally(sizes[std::bit_width(n)], matched);
            if (n < 65536) { exact[n].key = n; tally(exact[n], matched); }
            else if (!selected_count) {
                u32 i = (n * 2654435761u) >> 19;
                for (unsigned probe=0; ; ++probe, i=(i+1)&8191) {
                    if (probe == 128) { ++unclassified_large; break; }
                    Bin& b = bigger[i];
                    if (!b.key || b.key == n) { b.key=n; tally(b,matched); break; }
                }
            }
            if (selected_count && n>=65536 && large_count<std::size(large)) {
                Slice& slice=large[large_count++];
                slice.size=n; slice.matched=matched; slice.kind=c;
                if (head-base>=0x23fd000 && head-base<0x2a1c200) slice.key=u32(head-base);
                for (u64 offset=0;offset+8<=n;offset+=8) {
                    u64 w=ptr(p,u32(offset));
                    if (!w) slice.zero+=8;
                    else if (w-base<0x3400000) slice.image+=8;
                    else if (address_like(w)) slice.pointer+=8;
                    else if (printable(w)) slice.text+=8;
                }
            }
            if (selected_count && overlap(p,1)==0) tally(tails[c],matched);
        }
        return GetLastError() == ERROR_NO_MORE_ITEMS ? 0 : Memory;
    }
    void emit(JsonWriter& out) {
        out.number("walk_entries", visited);
        out.number("unused", unused);
        if (!selected_count) out.number("reported_overhead", overhead);
        out.number("trigger_slots",trigger_matched);
        out.number("effect_items",effect_matched);
        auto bins = [&](Text key, auto& list, bool rank) {
            if (rank) std::sort(std::begin(list), std::end(list),
                [](auto& a, auto& b) { return a.bytes > b.bytes; });
            out.arr(key);
            for (u32 i=0; i<std::size(list) && i<128; ++i) {
                auto& b = list[i];
                if (!b.count) continue;
                out.arr(); out.number({}, rank ? b.key : i);
                out.number({}, b.count); out.number({}, b.bytes); out.end_arr();
            }
            out.end_arr();
        };
        bins("classes", classes, false);
        bins("size_bits", sizes, false);
        bins("top_rvas", tables, true);
        bins("top_sizes", exact, true);
        if (!selected_count) {
            auto all = [&](Text name, const auto& bins) {
                out.arr(name);
                for (const auto& b: bins) if (b.count) {
                    out.arr(); out.number({},b.key); out.number({},b.count);
                    out.number({},b.bytes); out.end_arr();
                }
                out.end_arr();
            };
            all("small_sizes", exact);
            all("vtables", tables);
            out.number("unclassified_large", unclassified_large);
            all("large_sizes", bigger);
            if (cpu_lab) {
                out.number("resource_arrays",batch_count);
                out.number("live_resource_vectors",linked_vectors);
                out.number("direct_heap_refs",direct_refs);
                out.number("arrays_no_direct_heap_ref",unreferenced);
                out.arr("array_parents");
                for (const auto& b:parents_of_tables) if (b.count) {
                    out.arr(); out.number({},b.size); out.number({},b.offset);
                    out.number({},b.vtable); out.number({},b.count); out.end_arr();
                }
                out.end_arr();
            }
        }
        if (selected_count) {
            out.number("zero216",zero216);
            out.number("vector216",vector216);
            out.number("parents9088",parents9088);
            out.number("aligned9088",aligned9088);
            out.number("self216",self216);
            out.number("aux216",aux216);
            out.number("same216",same216);
            out.number("table_batches",table_batches);
            out.number("eligible_batches",eligible_batches);
            if (allocator216) {
                out.number("allocator_rva",allocator216-base);
                if (allocator216-base<0x33ffff8 && ptr(allocator216)-base<0x3400000)
                    out.number("allocator_vt",ptr(allocator216)-base);
            }
            out.arr("adjacent216");
            for (auto& r:adjacent216) {
                out.arr();for(auto v:r) out.number({},v);out.end_arr();
            }
            out.end_arr();
            out.arr("script416");
            for (u32 t=0;t<2;++t) {
                out.arr();out.number({},script416[t]);out.number({},rooted416[t]);out.end_arr();
            }
            out.end_arr();
            out.arr("origins");
            for (u32 i=0;i<std::size(watched);++i) {
                auto& d=details[i];
                if (!d.count) continue;
                out.obj();out.number("size",watched[i]);out.number("count",d.count);
                out.arr("word_counts");
                for (auto count:{d.zero,d.image,d.known,d.possible,d.printable_words}) out.number({},count);
                out.end_arr();out.arr("offset_counts");
                for (u32 k=0;k<96 && k<watched[i]/8;++k) {
                    out.arr();for (auto t:d.samples[k]) out.number({},t);out.end_arr();
                }
                out.end_arr();
                std::sort(std::begin(d.refs),std::end(d.refs),[](auto& a,auto& b){return a.count>b.count;});
                out.arr("parents");
                for (u32 j=0;j<24 && d.refs[j].count;++j) {
                    auto& r=d.refs[j];out.arr();
                    out.number({},r.family);out.number({},r.offset);out.number({},r.count);out.end_arr();
                }
                out.end_arr();out.end_obj();
            }
            out.end_arr();
            out.number("selected",u64(selected_count)*4096);
            bins("external_starts",tails,false);
            out.arr("large");
            for (u32 i=0; i<large_count; ++i) {
                auto& s=large[i];
                out.arr();
                for (u64 v: {u64(s.size),u64(s.matched),u64(s.key),u64(s.kind),s.zero,s.image,s.pointer,s.text})
                    out.number({},v);
                out.end_arr();
            }
            out.end_arr();
        } else {
            out.number("literal_bytes",sources);
            out.number("literal_duplicate_estimate",repeated);
            out.number("literal_first_repeat",repeated_once);
            out.number("literal_untracked",collisions);
            out.arr("node_layout");
            for (u32 i=0;i<2;++i) {
                out.obj();
                out.number("count",node_count[i]); out.number("bytes",node_total[i]);
                bins("fields",field_bytes[i],false);
                bins("sizes",node_sizes[i],true);
                out.end_obj();
            }
            out.end_arr();
        }
    }
};

int heap_census(Job& j, JsonWriter& out) {
    World w;
    if (j.size < 32 || (j.size-32)%8 || render_owner || !current_world(w) ||
        j.next<u64>() != w.game || j.next<u64>() != w.idler ||
        j.next<u64>() != w.db || j.next<u64>() != Tables{}.get(Country, 0) ||
        load<uint16_t>(w.idler + 0x594) != 1 ||
        !wcsstr(GetCommandLineW(), L"\\work\\native\\runs\\") ||
        !wcsstr(GetCommandLineW(), L"-dx11")) return Invalid;
    auto release = [](HeapCensus* p){ VirtualFree(p, 0, MEM_RELEASE); };
    std::unique_ptr<HeapCensus, decltype(release)> c((HeapCensus*)VirtualAlloc(
        nullptr, sizeof(HeapCensus), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), release);
    if (!c) return Memory;
    c->heap = GetProcessHeap();
    c->selected_count=(j.size-32)/8;
    c->selected=(const u64*)(j.code+32);
    for (u32 i=0;i<c->selected_count;++i) {
        u64 p=c->selected[i];
        if (!p || p>=1ull<<47 || p%4096 || (i && p<=c->selected[i-1])) return Invalid;
    }
    c->deadline = j.deadline;
    int rc = guarded([](void* p) { return ((HeapCensus*)p)->collect(); }, c.get());
    if (rc) return rc;
    auto drop=[](HeapCensus::Owner* p){VirtualFree(p,0,MEM_RELEASE);};
    std::unique_ptr<HeapCensus::Owner,decltype(drop)> storage(nullptr,drop);
    static_assert(sizeof(HeapCensus::Owner)==sizeof(HeapCensus::StringKey));
    storage.reset((HeapCensus::Owner*)VirtualAlloc(nullptr,
        HeapCensus::slots_count*sizeof(HeapCensus::Owner),MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE));
    if (!storage) return Memory;
    if (c->selected_count) c->owners=storage.get();
    else c->literals=(HeapCensus::StringKey*)storage.get();
    if (!HeapLock(c->heap)) return Memory;
    rc = guarded([](void* p) { return ((HeapCensus*)p)->walk(); }, c.get());
    if (!rc && c->batch_count) rc=guarded([](void* p){return ((HeapCensus*)p)->table_links();},c.get());
    if (!rc && c->owners) rc=guarded([](void* p){return ((HeapCensus*)p)->parents();},c.get());
    if (!HeapUnlock(c->heap) || rc) return rc ? rc : Memory;
    c->emit(out);
    return 0;
}

// Null lab only. Each original owner gets a distinct, uncompressed slot,
// even for equal strings. Two processes may share that slot. Bytes are never
// shared writable. The views outlive the bridge and all game destructors.
static u8* source_view = nullptr;
static u64 source_size = 0;
static HANDLE publication = nullptr;

static bool source_format(Text t) {
    return (t.starts_with(" file: ") ||
        (t.starts_with(" common/") && t.find(" at file: ") != Text::npos))
        && t.find(" line: ") != Text::npos && t.find('\0') == Text::npos;
}

struct LocalView {
    u8* p;
    ~LocalView() { if (p) UnmapViewOfFile(p); }
};

// One contiguous, uncompressed slot per source assignment. The temporary
// peer lookup exists only while loading. No runtime indirection or decoding.
struct SourceStream {
    static constexpr u32 limit = 256u<<20;
    static constexpr u32 bins = 1u<<21;
    struct Slot { u32 offset, next; };
    struct Lookup { u32 heads[bins]; Slot entries[bins]; };
    Lookup* cache = nullptr;
    SRWLOCK lock = SRWLOCK_INIT;
    u8* staging = nullptr;
    u32 cursor = 4096, entries = 0;
    u64 calls = 0, used = 0, matched = 0;
    u64 pair_a=0, pair_b=0;
    bool publisher = false;

    u32 available() const {
        return ((std::atomic<u32>*)staging)->load(std::memory_order_acquire);
    }
    u32 place(Text value) {
        const u32 stride = (u32(value.size())|15u)+1;
        if (publisher) {
            if (cursor+stride>limit) return 0;
            u32 result=cursor;
            std::memcpy(staging+cursor,value.data(),value.size()+1);
            cursor+=stride;
            ((std::atomic<u32>*)staging)->store(cursor,std::memory_order_release);
            return result;
        }
        auto hash=[](Text t){return std::hash<Text>{}(t)&(bins-1);};
        u32 end=available();
        if (end>limit) return 0;
        while (cursor<end && entries+1<bins) {
            auto s=(const char*)staging+cursor;
            auto e=(const char*)std::memchr(s,0,std::min<u32>(4096,end-cursor));
            if (!e || e-s<16) return 0;
            Text key(s,e-s);
            auto& head=cache->heads[hash(key)];
            u32 step=(u32(key.size())|15u)+1;
            if (cursor+step>end) return 0;
            cache->entries[++entries]={cursor,head};
            head=entries;
            cursor+=step;
        }
        auto link=&cache->heads[hash(value)];
        while (*link) {
            auto& slot=cache->entries[*link];
            if (slot.offset+stride<=end &&
                !std::memcmp(staging+slot.offset,value.data(),value.size()+1)) {
                *link=slot.next;
                return slot.offset;
            }
            link=&slot.next;
        }
        return 0;
    }
    void finish(JsonWriter& out) {
        AcquireSRWLockExclusive(&lock);
        if (staging) {
            source_size=available();
            UnmapViewOfFile(staging);
            staging=nullptr;
        }
        if (cache) { VirtualFree(cache,0,MEM_RELEASE); cache=nullptr; }
        ReleaseSRWLockExclusive(&lock);
        out.number("view",u64(source_view)+4096);
        out.number("size",source_size-4096);
        out.number("calls",calls); out.number("count",used);
        out.number("matched",matched);
    }
};
// One 64 KiB section, repeated as private-on-write views. Never reuse a
// returned slot within a live view, even when it still contains only zeros.
struct ResourcePages {
    static constexpr u32 span=65536, per_page=18, slots=per_page*16;
    struct Group {
        u64* methods;
        u8* view;
        u32 issued, live;
    };
    Group groups[4096]{};
    Group* current=nullptr;
    HANDLE backing=nullptr;
    SRWLOCK lock=SRWLOCK_INIT;
    u64 methods[4]{};
    u64 issued=0, released=0, unmapped=0, failed=0;
    std::atomic<u64> calls{0}, batches{0};
    static void release(Group* g, u64 p);
    bool open(u64 a,u64 b,bool reader) {
        u64 object=base+0x2adc1b0, table=base+0x277c7e8;
        if (ptr(object)!=table || ptr(table)!=base+0x21cff0 ||
            ptr(table,8)!=base+0x1d04210 || ptr(table,16)!=base+0x1d04200 ||
            ptr(table,24)!=base+0x16e4b0) return false;
        methods[0]=ptr(table);methods[1]=ptr(table,8);
        methods[2]=u64(release);methods[3]=ptr(table,24);
        wchar_t name[80];
        swprintf(name,std::size(name),L"Local\\StellarisZeros_%016llx%016llx",a,b);
        backing=reader ? OpenFileMappingW(FILE_MAP_READ,FALSE,name) :
            CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,span,name);
        if (!reader && backing && GetLastError()==ERROR_ALREADY_EXISTS) {
            CloseHandle(backing);backing=nullptr;
        }
        return backing!=nullptr;
    }
    bool assign(u64 v) {
        AcquireSRWLockExclusive(&lock);
        if (!current) {
            for (auto& g:groups) if (!g.view) {
                auto view=(u8*)MapViewOfFile(backing,FILE_MAP_COPY,0,0,span);
                if (view) {
                    g={methods,view,0,0};
                    current=&g;
                }
                break;
            }
        }
        bool ok=current!=nullptr;
        if (ok) {
            auto& g=*current;
            u32 k=g.issued++;
            u8* dst=g.view+(k/per_page)*4096+(k%per_page)*224;
            put(v,u64(dst));put(v+8,0x1b0000001bull);put(v+16,u64(&g));
            ++issued;++g.live;
            if (g.issued==slots) current=nullptr;
        } else ++failed;
        ReleaseSRWLockExclusive(&lock);
        return ok;
    }
    bool drop(Group& g,u64 p) {
        AcquireSRWLockExclusive(&lock);
        bool owned=g.view && p-u64(g.view)<span;
        if (owned) {
            ++released;
            if (!--g.live) {
                if (current==&g) current=nullptr;
                if (UnmapViewOfFile(g.view)) {g.view=nullptr;++unmapped;}
                else ++failed;
            }
        }
        ReleaseSRWLockExclusive(&lock);
        return owned;
    }
    void audit(JsonWriter& out,bool warm) {
        AcquireSRWLockExclusive(&lock);
        u64 addresses[4096],n=0;
        for (auto& g:groups) if (g.view) {
            addresses[n++]=u64(g.view);
            if (warm) for (u32 j=0;j<span;j+=4096) (void)*(volatile u8*)(g.view+j);
        }
        auto made=issued,freed=released,removed=unmapped,errors=failed;
        ReleaseSRWLockExclusive(&lock);
        out.number("calls",calls.load());out.number("batches",batches.load());
        out.number("issued",made);out.number("released",freed);
        out.number("unmapped",removed);out.number("failed",errors);
        out.arr("views");for (u64 i=0;i<n;++i) out.number({},addresses[i]);out.end_arr();
    }
};
static ResourcePages resources;
void ResourcePages::release(Group* g,u64 p) {
    // Vector growth still uses the native allocator. Delegate those frees.
    if (p && !resources.drop(*g,p)) call<void>(0x1d04200,base+0x2adc1b0,p);
}

static SourceStream stream;

#ifndef BRIDGE_HOST_TEST
extern "C" __declspec(dllexport) int StellarisSourcePair(u64 a,u64 b,u32 role) {
    if (!a || !b || role>3 || !base || source_view || stream.staging ||
        !wcsstr(GetCommandLineW(), L"\\work\\native\\runs\\") ||
        !wcsstr(GetCommandLineW(), L"-dx11") ||
        std::memcmp((void*)(base+0x1743aa),"\x83\x3b\x01\x74\x09",5)) return Invalid;
    if ((role&2) && !resources.open(a,b,role&1)) return Invalid;
    role&=1;
    wchar_t name[80];
    swprintf(name,std::size(name),L"Local\\StellarisRaw_%016llx%016llx",a,b);
    auto file=role==0 ? CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,
        0,SourceStream::limit,name) : OpenFileMappingW(FILE_MAP_READ,FALSE,name);
    if (!file) return Memory;
    bool collision=!role && GetLastError()==ERROR_ALREADY_EXISTS;
    std::unique_ptr<void,decltype(&CloseHandle)> handle(file,CloseHandle);
    if (collision) return Invalid;
    LocalView stage{(u8*)MapViewOfFile(file,role?FILE_MAP_READ:FILE_MAP_WRITE,0,0,SourceStream::limit)};
    LocalView view{(u8*)MapViewOfFile(file,FILE_MAP_COPY,0,0,SourceStream::limit)};
    if (!view.p || !stage.p) return Memory;
    if (role) {
        stream.cache=(SourceStream::Lookup*)VirtualAlloc(nullptr,sizeof(SourceStream::Lookup),
            MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
        if (!stream.cache) return Memory;
    } else {
        new (stage.p) std::atomic<u32>(4096);
        publication=handle.release();
    }
    stream.pair_a=a; stream.pair_b=b;
    stream.publisher=!role;
    stream.staging=stage.p; stage.p=nullptr;
    source_view=view.p; view.p=nullptr;
    return 0;
}

// The native constructor has already set self, data, size and allocator.
// Only replace its reserve/zero step. Its final size write is unchanged.
extern "C" __declspec(dllexport) void StellarisResourceInit(u64 v,u32 count,u64 caller,u64 parent) {
    ++resources.calls;
    if (caller==base+0x461061 && id(parent,16)==284 && id(parent,20)<284 &&
        ptr(parent,8)+32ull*id(parent,20)+8==v) {
        ++resources.batches;
        if (count==27 && !ptr(v) && !ptr(v,8) &&
            ptr(v,16)==base+0x2adc1b0 && ptr(v-8)==v &&
            resources.backing && resources.assign(v)) return;
    }
    call<void>(0x2d9390,v,count);
    u32 prior=id(v,12);
    if (prior<count) std::memset((void*)(ptr(v)+8ull*prior),0,8ull*(count-prior));
}

// Only the resource array copy loop, after its own reserve and size update.
// The original copy handles overlap and all sizes outside the observed class.
extern "C" __declspec(dllexport) void StellarisResourceCopy(u64 v,u64 src) {
    u64 dst=ptr(v), n=u64(int32_t(id(v,12)))*8;
    if (n==216 && std::memcmp((const void*)dst,(const void*)src,216)==0) return;
    call<void>(0x21ef860,dst,src,n);
}

// The two fixed parsing paths receive a fully constructed temporary. Return
// the same strlen as their original loops. Leave non-empty or nonstandard
// destinations to the game's assignment function.
extern "C" __declspec(dllexport) u64 StellarisSourceAssign(u64 dst,u64 temp) {
    auto data=ptr(temp,40)<16 ? temp+16 : ptr(temp,16);
    auto str=(const char*)data;
    u64 len=std::strlen(str);
    bool saved=false;
    if (len>=16 && len<=4095 && !id(dst) && !ptr(dst,8) &&
        !ptr(dst,32) && ptr(dst,40)==15 && source_format(Text(str,len))) {
        AcquireSRWLockExclusive(&stream.lock);
        if (stream.staging) {
            ++stream.calls;
            if (u32 offset=stream.place(Text(str,len))) {
                put(dst+16,u64(source_view+offset));
                put(dst+32,len); put(dst+40,len|15ull);
                put(dst,u32(1));
                ++stream.used; stream.matched+=(len|15ull)+1;
                saved=true;
            }
        }
        ReleaseSRWLockExclusive(&stream.lock);
    }
    if (!saved) call<void>(0x1742f0,dst,str,len);
    return len;
}
#endif

static int shared_sources(Job& j, JsonWriter& out) {
    World w;
    if (j.size != 57 || render_owner || !current_world(w) ||
        j.next<u64>() != w.game || j.next<u64>() != w.idler ||
        j.next<u64>() != w.db || j.next<u64>() != Tables{}.get(Country, 0) ||
        load<uint16_t>(w.idler + 0x594) != 1 ||
        !wcsstr(GetCommandLineW(), L"\\work\\native\\runs\\") ||
        !wcsstr(GetCommandLineW(), L"-dx11")) return Invalid;
    u8 mode = j.next<u8>();
    u64 a = j.next<u64>(), b = j.next<u64>(), size = j.next<u64>();
    if (!a || !b || a!=stream.pair_a || b!=stream.pair_b) return Invalid;
    if (mode==4 && resources.backing && !stream.staging && size<=1) {
        resources.audit(out,size!=0);
        return 0;
    }
    if (mode == 3) {
        if (!source_view || !stream.staging || (stream.publisher && size)) return Invalid;
        stream.finish(out);
        return source_size>4096 && (!size || size==source_size-4096) ? 0 : Invalid;
    }
    if (mode == 2) {
        constexpr u32 skip=4096;
        if (!source_view || stream.staging || size>SourceStream::limit || source_size != size+skip) return Invalid;
        if (publication) { CloseHandle(publication); publication = nullptr; }
        // No raw addresses in reports. Touch once only for the warm audit.
        volatile u8* bytes = source_view+skip;
        u64 sum = 0;
        for (u64 i=0; i<size; i+=4096) sum += bytes[i];
        out.number("checked",sum);
        out.number("view",u64(source_view)+skip);
        return 0;
    }
    return Invalid;
}

int execute(Job& job) {
    if (reloading != (job.command == Rebind)) return reloading ? Reloading : Invalid;
    if (job.command == LoadSave || job.command == Rebind || job.command == RenderMode ||
        job.command == ProfileHeap || job.command == ShareSources) {
        if (GetTickCount64() >= job.deadline) return Timeout;
        return guarded([](void* p) -> int {
            auto& j = *static_cast<Job*>(p);
            try {
                // The idler can re-enter the event pump with +5d0 set even
                // after rebind. Only defer the original, untouched request.
                // Never replay a load, wait on restore, or accept another world.
                const bool start = j.command == RenderMode && j.size == 33 &&
                                   (j.code[32] == 3 || j.code[32] == 7);
                if (cpu_lab && !render_owner && !j.pc &&
                    (start || j.command == LoadSave || j.command == ProfileHeap)) {
                    World w;
                    unsigned reason=0;
                    if (!current_world(w,&reason) && reason==128) {
                        ++j.busy_frames;
                        return Yield;
                    }
                }
                j.json.clear();
                JsonWriter out{j.json};
                out.obj();
                int rc = j.command == ShareSources ? shared_sources(j, out) :
                         j.command == ProfileHeap ? heap_census(j, out) :
                         j.command == RenderMode ? render_mode(j, out) :
                         j.command == LoadSave ? load_save(j, out) : rebind(j, out);
                if (rc) return rc;
                out.end_obj();
                j.used = u32(j.json.size());
                return 0;
            } catch (Error e) { return e; }
            catch (const std::bad_alloc&) { return Limit; }
        }, &job);
    }
    if (job.advance) {
        return guarded([](void* p) -> int {
            try { return static_cast<Advance*>(p)->step(); }
            catch (Error e) { return e; }
            catch (const std::bad_alloc&) { return Limit; }
        }, job.advance.get());
    }
    if (GetTickCount64() >= job.deadline) return Timeout;
    if (job.command == DrainCommands)
        return guarded([](void* p) { return static_cast<Drain*>(p)->step(); }, &job.drain);
    if (job.command == BatchCheck || job.command == RunUntil) {
        Batch b(job);
        int rc = guarded([](void* p) -> int {
            auto& b = *static_cast<Batch*>(p);
            if (b.j.command == BatchCheck) return b.run();
            try {
                b.j.advance = std::make_unique<Advance>(b.j);
                return b.j.advance->start(b);
            } catch (Error e) { return e; }
            catch (const std::bad_alloc&) { return Limit; }
        }, &b);
        if (b.cmd || b.child) {
            if (guarded([](void* p) { return static_cast<Batch*>(p)->cleanup(); }, &b)) {
                if (!b.council_stage) return Memory;
                b.council_stage = 7;
                rc = Memory;
            }
        }
        // Error replies contain no partial validity mask. Encode only the
        // failed item, phase and error kind, never a process address.
        if (b.council_stage && (rc == Memory || rc == Invalid))
            return -1000 - int(job.used) * 16 - b.council_stage - (rc == Memory ? 8 : 0);
        return rc;
    }
    if (job.command >= SnapEconomy) return snapshot(job);
    return guarded([](void* p) { return static_cast<Job*>(p)->step(); }, &job);
}

bool pumping;
LONGLONG drain_ticks;

Job* acquire_job() {
    AcquireSRWLockShared(&queue_lock);
    Job* job = pending.load();
    if (job) InterlockedIncrement(&job->refs);
    ReleaseSRWLockShared(&queue_lock);
    return job;
}

// Only replace the active, fastest-speed portion of RunUntil. Let the game
// own tick construction and session synchronization. Return to the pump for
// Advance::step as soon as the date changes, even during a long request.
void simulation_frame(u64 idler, bool update) {
    Job* job = update && render_owner == idler && GetCurrentThreadId() == main_tid &&
               !pumping ? acquire_job() : nullptr;
    auto a = job && job->command == RunUntil ? job->advance.get() : nullptr;
    bool handled = false;
    // Ignoring events relies on the normal UI to apply automatic pauses.
    constexpr u32 required = Advance::OnEvent | Advance::PauseOnStop;
    if (a && a->phase == Advance::Running && a->app == idler &&
        (a->flags & required) == required) {
        auto active = [&] {
            return pending == job && GetTickCount64() < job->deadline && a->bound() &&
                !a->stopped() && num(idler, 0x590) == 4 && !byte(idler, 0x5d0);
        };
        pumping = true; // nested event pumps must not re-enter this job
        const int limit=cpu_lab && lab_calendar.single_step ? 1 : 10;
        for (int n = 0; n < limit && active(); ++n) {
            if (num(a->game, 0xc0) != a->last_checked_raw || a->event()) break;
            handled = true;
            u32 rng=cpu_lab ? id(base,0x33660d8) : 0;
            auto start = cpu_lab ? LabCalendar::counter() : 0;
            call<void>(0x1dda70, ptr(idler, 0x140)); // CGameApplication::Update
            if (cpu_lab) lab_calendar.update_ticks += LabCalendar::counter() - start;
            if (cpu_lab) lab_calendar.delta(rng,false);
            // Match the original Update -> CheckTick pair even if Update
            // crossed midnight. Stopping between them loses the queued tick.
            if (!active()) break;
            if (a->event()) {
                // Update raised a popup. Finish this frame in the stock idler
                // before pausing so it records the prior running state. With
                // update=false it skips Update (3cfbc5) but still runs
                // CheckTick through +110 (3d05d8 -> a38d92).
                call<void>(0x3cfb90, idler, false);
                break;
            }
            if (cpu_lab) rng=id(base,0x33660d8);
            start = cpu_lab ? LabCalendar::counter() : 0;
            bool advanced = call<bool>(0xa44a00, idler, load<float>(idler + 0xe0));
            if (cpu_lab) lab_calendar.check_ticks += LabCalendar::counter() - start;
            if (cpu_lab) lab_calendar.delta(rng,true);
            if (!advanced) break;
            ++simulation_steps;
        }
        pumping = false;
    }
    if (job) job->release();
    if (!handled) call<void>(0x3cfb90, idler, update);
}

bool dispatch() {
    Job* job = acquire_job();
    if (!job) return false;
    // Serialize the mode switch with a pipe timeout or disconnect.
    int result;
    if (job->command == RenderMode) {
        AcquireSRWLockExclusive(&queue_lock);
        result = pending == job ? execute(*job) : Cancelled;
        ReleaseSRWLockExclusive(&queue_lock);
    } else result = execute(*job);
    auto a = job->advance.get();
    if (result != Yield || (a && a->next_ticks)) {
        // Serialize the final write with cancellation, even if the pump outlives the pipe.
        AcquireSRWLockExclusive(&queue_lock);
        if (pending == job) {
            if (result == Yield && a->phase == Advance::Running)
                result = guarded([](void* p) { return static_cast<Advance*>(p)->apply_ticks(); }, a);
            if (result != Yield || a->phase == Advance::Pausing) job->restore_ticks();
            if (result != Yield) pending = nullptr;
        }
        ReleaseSRWLockExclusive(&queue_lock);
    }
    if (result != Yield) {
        job->status = result;
        SetEvent(job->done);
    }
    bool again = result == 0 && job->command != LoadSave;
    job->release();
    return again;
}

void drain() {
    // A single pipe worker publishes the next job only after sending the
    // previous reply. Give that round trip one shared budget per pump.
    // Idle frames and WAIT_COND never spin or re-enter the same job.
    if (!pending.load(std::memory_order_relaxed) || !dispatch()) return;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    const auto until = t.QuadPart + drain_ticks;
    unsigned spins = 0;
    do {
        if (pending.load(std::memory_order_relaxed)) {
            if (!dispatch()) return;
            spins = 0;
        } else if (++spins % 16 == 0) {
            SwitchToThread();
        } else {
            for (int i = 0; i < 16; ++i) YieldProcessor();
        }
        QueryPerformanceCounter(&t);
    } while (t.QuadPart < until);
}

void HookedPumpEvents(void* dev) {
    if (u64(__builtin_return_address(0)) == base + caller_rva) {
        DWORD tid = GetCurrentThreadId(), unset = 0;
        main_tid.compare_exchange_strong(unset, tid);
        if (main_tid == tid && !pumping) {
#ifndef BRIDGE_HOST_TEST
            if (cpu_lab) headless::pump();
#endif
            pumping = true;
            drain();
            original(dev);
            pumping = false;
            return;
        }
    }
    original(dev);
}

bool install() {
    original = reinterpret_cast<Pump>(base + pump_rva);
    for (int i = 0; i < 3000; ++i) {
        u64 device = 0;
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(base + 0x2b21568),
                              &device, sizeof device, nullptr) && device) {
            auto p = reinterpret_cast<void**>(device + 0x238);
            void* value = nullptr;
            if (!ReadProcessMemory(GetCurrentProcess(), p, &value, sizeof value, nullptr)) return false;
            const bool dummy=cpu_lab && value==(void*)(base+0x1ef71e0) &&
                             *(u64*)device==base+0x24eadcc;
            if(dummy) original=reinterpret_cast<Pump>(value);
            if (value == (void*)original
                && InterlockedCompareExchangePointer(p, (void*)HookedPumpEvents, value) == value) {
                slot = p;
#ifndef BRIDGE_HOST_TEST
                if (cpu_lab) headless::driver(dummy);
#endif
                return true;
            }
        }
        Sleep(10);
    }
    return false;
}

void cancel_pending() {
    AcquireSRWLockExclusive(&queue_lock);
    if (auto job = pending.exchange(nullptr)) job->restore_ticks();
    ReleaseSRWLockExclusive(&queue_lock);
}

void restore() {
    cancel_pending();
    restore_draw();
    if (slot) {
        guarded([](void* p) {
            InterlockedCompareExchangePointer(static_cast<void**>(p), (void*)original, (void*)HookedPumpEvents);
            return 0;
        }, slot);
        slot = nullptr;
    }
}

DWORD parent_pid() {
    auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    DWORD parent = 0;
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == GetCurrentProcessId()) {
            parent = entry.th32ParentProcessID;
            break;
        }
    }
    CloseHandle(snapshot);
    return parent;
}

DWORD authorized_pid() {
    std::wstring path(32768, L'\0');
    DWORD length = GetModuleFileNameW(self_module, path.data(), DWORD(path.size()));
    if (!length || length >= path.size()) return 0;
    path.resize(length);
    auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return 0;
    path.resize(slash + 1);
    path += L"bridge_" + std::to_wstring(GetCurrentProcessId()) + L".pid";

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND ? parent_pid() : 0;

    char digits[11]; // Ten decimal digits fit in a DWORD. Detect trailing data.
    DWORD count = 0;
    BOOL read = ReadFile(file, digits, sizeof digits, &count, nullptr);
    CloseHandle(file);
    if (!DeleteFileW(path.c_str()) || !read || count == sizeof digits) return 0;
    DWORD pid = 0;
    auto [end, error] = std::from_chars(digits, digits + count, pid);
    return error == std::errc{} && end == digits + count && pid ? pid : 0;
}

bool transfer(HANDLE pipe, void* data, DWORD size, bool write = false) {
    auto p = (char*)data;
    while (size) {
        DWORD n;
        BOOL ok = write ? WriteFile(pipe, p, size, &n, nullptr)
                        : ReadFile(pipe, p, size, &n, nullptr);
        if (!ok || !n) return false;
        size -= n;
        p += n;
    }
    return true;
}

int wait_for_job(HANDLE pipe, Job& job, DWORD timeout) {
    if (job.command != RunUntil)
        return WaitForSingleObject(job.done, timeout) == WAIT_OBJECT_0 ? 0 : Timeout;
    // Detect a disconnected client even when the game stops pumping.
    auto until = job.deadline + 250; // bounded grace to pause on timeout
    for (;;) {
        auto now = GetTickCount64();
        if (now >= until) return Timeout;
        HANDLE events[] = {job.done, cancel_advance};
        auto rc = WaitForMultipleObjects(2, events, FALSE, DWORD(std::min<u64>(25, until - now)));
        if (rc == WAIT_OBJECT_0) return 0;
        if (rc == WAIT_OBJECT_0 + 1) return Cancelled;
        if (rc != WAIT_TIMEOUT || !PeekNamedPipe(pipe, nullptr, 0, nullptr, nullptr, nullptr))
            return Timeout;
    }
}

bool serve(HANDLE pipe) {
    Header h;
    while (transfer(pipe, &h, sizeof h)) {
        if (h.size > max_bytes || !h.timeout_ms || h.timeout_ms == INFINITE) break;
        void* storage = std::malloc(sizeof(Job) + h.size + Snapshot::scratch_size(h.command));
        if (!storage) break;
        auto job = new (storage) Job;
        job->code = (u8*)(job + 1);
        job->size = h.size;
        if (!transfer(pipe, job->code, h.size)) {
            job->release();
            break;
        }
        int status = 0;
        if (h.command == Ping) {
            void* hook = nullptr;
            if (slot) ReadProcessMemory(GetCurrentProcess(), slot, &hook, sizeof hook, nullptr);
            u32 info[] = {GetCurrentProcessId(), main_tid.load(), hook == (void*)HookedPumpEvents};
            if (!job->append(&base, sizeof base) || !job->append(info, sizeof info)) status = Limit;
        } else if (h.command == Unhook) {
            restore();
        } else if (reloading && h.command != Rebind) {
            status = Reloading;
        } else if (h.command == DrainCommands && h.size != 8) {
            status = Invalid;
        } else if ((h.command == ReadBatch || h.command == ExecVM ||
                    (h.command >= BatchCheck && h.command <= RenderMode) ||
                    h.command == ProfileHeap || h.command == ShareSources ||
                    (h.command == LabLoad && cpu_lab)) && job->done) {
            job->lab_load = h.command==LabLoad;
            job->command = job->lab_load ? u32(LoadSave) : h.command;
            if (h.command == DrainCommands) {
                job->drain.minimum = std::clamp(job->next<u32>(), 1u, 16u);
                auto ms = job->next<u32>();
                h.timeout_ms = std::min({h.timeout_ms, ms ? ms : 1000u, 10000u});
            }
            job->deadline = GetTickCount64() + h.timeout_ms;
            AcquireSRWLockExclusive(&queue_lock);
            pending = job;
            ReleaseSRWLockExclusive(&queue_lock);
            if (render_owner) WakeConditionVariable(&work_ready);
            status = wait_for_job(pipe, *job, h.timeout_ms);
            if (status) {
                cancel_pending();
                if (h.command == RenderMode) restore_draw();
            } else {
                status = job->status;
                // Commit only a completed, acknowledged pump result. A late
                // callback after a pipe timeout cannot lift the reload guard.
                if (h.command == Rebind && !status) {
                    bound_world = job->candidate;
#ifndef BRIDGE_HOST_TEST
                    if (cpu_lab) headless::reload_stage(7);
#endif
                    reloading = false;
                }
            }
            if (h.command == DrainCommands && (!status || status == Timeout)) {
                job->drain.reply(job->json, !status);
                job->used = u32(job->json.size());
                status = 0;
            }
        } else status = Invalid;
        // On timeout the pump may still own and modify the output.
        bool discard = status == Timeout || ((h.command == ReadBatch || h.command >= BatchCheck) && status);
        Reply reply{status, discard ? 0u : job->used};
        bool sent;
        if (reply.size && reply.size <= 512) {
            // One wakeup for a short VM response or an array of validity bytes.
            char packet[sizeof(Reply) + 512];
            std::memcpy(packet, &reply, sizeof reply);
            auto data = h.command >= SnapEconomy ? job->json.data() : job->output;
            std::memcpy(packet + sizeof reply, data, reply.size);
            sent = transfer(pipe, packet, sizeof reply + reply.size, true);
        } else {
            sent = transfer(pipe, &reply, sizeof reply, true)
                && (!reply.size || transfer(pipe, h.command >= SnapEconomy ? job->json.data() : job->output,
                                             reply.size, true));
        }
        job->release();
        if (h.command == Unhook) return true;
        if (!sent) break;
    }
    return false;
}

DWORD WINAPI worker(void*) {
    base = u64(GetModuleHandleW(nullptr));
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    drain_ticks = frequency.QuadPart * 300 / 1000000;
    DWORD allowed = authorized_pid();
#ifndef BRIDGE_HOST_TEST
    cpu_lab=headless::start(base,allowed);
#endif
    wchar_t name[80];
    swprintf(name, std::size(name), L"\\\\.\\pipe\\stellaris_bridge_%lu", GetCurrentProcessId());
    HANDLE pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 1;
    swprintf(name, std::size(name), L"Local\\stellaris_cancel_advance_%lu", GetCurrentProcessId());
    cancel_advance = CreateEventW(nullptr, TRUE, FALSE, name);
    if (allowed && cancel_advance && install()) {
        while (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            ULONG client = 0;
            bool stop = GetNamedPipeClientProcessId(pipe, &client) && client == allowed && serve(pipe);
            if (stop) {
#ifndef BRIDGE_HOST_TEST
                if(cpu_lab) headless::shutdown(base);
#endif
                break;
            }
            if (client == allowed) restore_draw();
            DisconnectNamedPipe(pipe);
        }
        restore();
    }
    if (cancel_advance) CloseHandle(cancel_advance);
    CloseHandle(pipe);
    return 0;
}
} // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        self_module = module;
        HANDLE thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (!thread) return FALSE;
        CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH && !reserved) {
        restore();
    }
    return TRUE;
}
