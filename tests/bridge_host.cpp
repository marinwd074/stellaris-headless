// Standalone Win64 simulation. No game process, injection or game code.
#include <cassert>
#include <cstdint>
static uintptr_t host_function(uint32_t);
#undef NOMINMAX
#define BRIDGE_HOST_TEST
#include "../native/bridge.cpp"

namespace {
std::vector<u8> image(0x3900000);
u64 cursor, game_ptr, app_ptr, country, colony, planet, job_ptr, tech, building, district;
u64 alloc(size_t n) {
    u64 p = cursor;
    cursor += (n + 15) & ~size_t(15);
    assert(cursor < base + 0x100000);
    return p;
}
u64 vec(u64 p, u32 off, u32 count, u32 stride) {
    u64 data = alloc(count * stride);
    put(p + off, data);
    put(p + off + 12, count);
    return data;
}
u64 entry(Pool pool, u32 index, size_t size) {
    auto slot = base + pools[pool].rva;
    if (!ptr(slot)) {
        put(slot, alloc(0x30));
        put(ptr(slot) + 0x18, alloc(64));
        put(ptr(slot) + 0x20, 4u);
    }
    auto p = alloc(size);
    put(ptr(ptr(slot), 0x18) + index * 16 + 8, p);
    put(p + pools[pool].ref, index);
    return p;
}
u64 definition(const char* key, u32 db = 0) {
    auto p = alloc(0xa00);
    u64 n = std::strlen(key), dest = p + 0x20;
    if (n >= 16) { dest = alloc(n + 1); put(p + 0x20, dest); }
    std::memcpy((void*)dest, key, n);
    put(p + 0x30, n);
    put(p + 0x38, std::max<u64>(15, n));
    if (db) {
        auto d = alloc(0x68);
        put(base + db, d);
        put(vec(d, 0x58, 1, 8), p);
    }
    return p;
}
using Table = Snapshot::Output;
int calls = 0, releases = 0;
u32 product_vt, record_size;
bool fail_price = false;
i64* loyalty(u64 subject, i64* out, u64 text) {
    assert(subject && !text); *out = 75000; return out;
}
u8 cooldown(u64 agreement, int* months, int* date) {
    assert(agreement); *months = 2; *date = day_one + 60*24; return 1;
}
i64* naval(u64 p, i64* out, u8 a, u8 b, u64 text) {
    assert(p == country && !a && !b && !text);
    *out = 82 * scale;
    return out;
}
int leaders(u64 c, u64 cls, u64 text) { assert(c == country && cls && !text); return 3; }
i64* cap(u64 r, i64* out, u64 c) { assert(r && c == country); *out = 900000; return out; }
i64* research_price(u64 t, i64* out, u64 c, int level, u64 text) {
    assert(t == tech && level == 3 && c == country && !text);
    *out = 125000;
    return out;
}
i64* cohesion(u64 p, i64* out, u64 context, u64 text) {
    assert(p && context && !text); *out = -25000; return out;
}
int capacity(u64 p, u64 text) { assert(p == planet + 0x20 && !text); return 12; }
int ascend_cost(u64 p, Table* t, u64 text) {
    assert(p == colony && !text && !t->v.data[0]);
    t->v.data[0] = 500 * scale;
    return 1;
}
int built(u64 p, u8 queued) { assert(p == colony && !queued); return 3; }
int type_cap(u64 p, u64 d) { assert(p == planet + 0x20 && d == district); return 7; }
int by_type(u64 p, u64 d, u8 queued) { assert(p == colony && d == district && !queued); return 1; }
u8 skip_cap(u64 d, u64 p) { assert(d == district && p == planet + 0x20); return 0; }
i64* factor(u64 p, i64* out) { assert(p == job_ptr); *out = scale; return out; }
void pop_accounts(u64 p, Table* output, Table* upkeep, u64 a, u64 b) {
    assert(p == job_ptr && output && upkeep && !a && !b);
}
void output(u64 p, Table* t, i64 f, u64 text) {
    assert(p == job_ptr + 0x18 && f == scale && !text);
    assert(!t->v.data[0] && t->v.count == 1 && t->v.data == t->aux.data);
    t->v.data[0] = scale;
}
void deposit(u64 p, u64 c, Table* a, Table* b, Table* third) {
    assert(p && c == country && !a->v.data[0] && !b->v.data[0] && !third->v.data[0]);
    a->v.data[0] = 100000;
    b->v.data[0] = 25000;
    third->v.data[0] = -5000;
}
u64 factory() { auto p = alloc(record_size); put(p, base + product_vt); return p; }
u64 seat_def;
int seat_live, seat_freed, seat_failure;
u64 local_country(u64 game) { assert(game == game_ptr); return country; }
u64 active_owner;
unsigned owner_deletes;
void retire_owner(u64 p, int destroy) {
    assert(p==active_owner && destroy==1 && ptr(country,0x1fa8)==p);
    ++owner_deletes;
}
template<u32 vt> u64 seat_factory() {
    assert(!seat_live);
    ++seat_live;
    auto p = alloc(0x30);
    put(p, base + vt);
    return p;
}
u8 seat_valid(u64 p, void* text) {
    assert(!text && seat_live == 1);
    if (ptr(p) == base + 0x25883d8) {
        assert(id(p, 0x20) == 0 && ptr(p, 0x28) == seat_def);
        return 0;
    }
    assert(id(p, 0x20) == 12 && id(p, 0x24) == 34);
    if (seat_failure == 1) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
    return 1;
}
void seat_free(u64 p, int destroy) {
    assert(destroy == 1 && seat_live == 1);
    --seat_live;
    ++seat_freed;
    if (seat_failure == 2 && ptr(p) == base + 0x2588268)
        RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
}
void check_seat_ownership() {
    cpu_lab = true;
    auto layout = [](u32 fac, u32 size, u32 vt, u32 valid, u32 dtor) {
        put(base + fac, u8(0xb9));
        put(base + fac + 1, size);
        put(base + fac + 5, u8(0xe8));
        put(base + fac + 6, 0x21ecda0 - fac - 10);
        put(base + vt, base + dtor);
        put(base + vt + 64, base + valid);
    };
    layout(0x7a18f0,0x30,0x25883d8,0x78d950,0x1caf90);
    layout(0x7a1950,0x28,0x2588268,0x78dd20,0x1cafd0);
    seat_def = definition("seat", 0x3357788);
    auto seats = global(0x3357788), writer = alloc(0x80);
    put(app_ptr + 0x1080, writer);
    auto batch = [&](int expected, u32 index = 0, u64 delta = 0) {
        Job j;
        u8 packet[128]{};
        j.code = packet;
        j.command = BatchCheck;
        j.deadline = GetTickCount64() + 3000;
        auto add = [&](auto v) { put(u64(j.code) + j.size, v); j.size += sizeof(v); };
        add(u8(4)); add(2u); add(country); add(global(0x335a370) + delta);
        add(game_ptr); add(app_ptr); add(global(pools[Country].rva));
        add(seats); add(ptr(seats, 0x58));
        add(u8(0)); add(index); add(seat_def);
        add(u8(1)); add(12u); add(u64(34));
        int rc = execute(j);
        assert(rc == expected && !seat_live);
        if (!rc) assert(j.used == 2 && !j.output[0] && j.output[1] == 1);
        if (rc == Yield) assert(!j.pc && !j.used);
        CloseHandle(j.done);
        std::free(j.output);
    };
    batch(-1001, 0, 1); // wrong generation
    batch(-1002, 1); // stale definition index
    put(writer + 0x68, u8(1));
    batch(Yield);
    put(writer + 0x68, u8(0));
    assert(!seat_freed);
    seat_failure = 1;
    batch(-1029); // second IsValid throws
    assert(seat_freed == 2);
    seat_failure = 2;
    batch(-1030); // deleting destructor itself faults, no retry
    assert(seat_freed == 4);
    seat_failure = 0;
    batch(0);
    assert(seat_freed == 6);
    put(app_ptr + 0x1080, u64(0));
    put(base + 0x3357788, u64(0));
    cpu_lab = false;
    calls = 0;
}
void price(u64 p, Table* cost, Table* second, u64 text) {
    assert(ptr(p, 8) == building && !id(p, product_vt == 0x2560d50 ? 0x18 : 0x10));
    assert(!text && cost != second && !cost->v.data[0] && !second->v.data[0]);
    if (fail_price) throw Memory;
    cost->v.data[0] = 500000;
    second->v.data[0] = 100000;
}
i64* days(u64 p, i64* out) {
    assert(product_vt != 0x2585af0 && ptr(p, 8) == building);
    *out = 450000;
    return out;
}
i64* district_speed(u64 p, i64* out, u64 text) {
    assert(product_vt == 0x2585af0 && ptr(p, 8) == building && !text);
    *out = 125000;
    return out;
}
i64* district_work(u64 definition, i64* out, u64 modifiers, u64 text) {
    assert(definition == building && modifiers == colony + 0x170 && !text);
    *out = 562500;
    return out;
}
void release_product(u64 p, u64 size) { assert(p && size == record_size); ++releases; }

u8 predicate(u64 p) { assert(p); return 1; }
int fleet_limit(u64 p, u64 tooltip) { assert(p && !tooltip); return 24; }
i64* army_power(u64 p, i64* out) { assert(p); *out = 4275000; return out; }
u8 negative(u64 p) { assert(p); return 0; }
i64* agenda_target(u64 p, i64* out, u64 c, u64 text) {
    assert(p && c == country && !text); *out = 75 * scale; return out;
}
void fund(u64 c, i64* out, u64 text) {
    assert(c == country && !text); *out = 125 * scale;
}
int perk_slots(u64 c) { assert(c == country); return 3; }
void tradition_price(Table* t, u64 c, u64 text) {
    assert(c == country && !text && !t->v.data[0]);
    t->v.data[0] = 300 * scale;
}
void recruit_price(u64 l, Table* t, i64 factor, u64 text) {
    assert(l && factor == scale && !text && !t->v.data[0]);
    t->v.data[0] = 100 * scale;
}
void edict_price(u64 c, Table* t, u64 def, u64 text) {
    assert(c == country && def && !text && !t->v.data[0]);
    t->v.data[0] = 510000;
}
void edict_upkeep(u64 ctx, Table* t, i64 factor, u64 text) {
    assert(id(ctx, 0) == 0 && id(ctx, 4) == empty && ptr(ctx, 8) == country + 0x3670);
    assert(ptr(ctx, 0x10) && factor == scale && !text && !t->v.data[0]);
    t->v.data[0] = 425000;
}
void upkeep(u64 c, Table* t) {
    assert(c == country && t->v.count == 1 && !t->v.data[0]);
    t->v.data[0] = 300000;
}
int current_level(u64 n, u64 text) { assert(n && !text); return 14; }
int max_level(u64 n, u64 ctx, u64 text) { assert(n && ctx == n + 0xe8 && !text); return 50; }
u8 accept(u64 c, u64 a, u8 yes, u64 text) {
    assert(c == country && yes == 1 && !text && id(a, 0x28) == 1); return 1;
}
void occupation(u64 w, i64* out, u8 side, int* first, int* second) {
    assert(w && first && second); *out = side ? 12345 : 45678;
}
void cost(u64 p, i64* out, u64 text) { assert(p && !text); *out = 700000; }
void threshold(u64 p, i64* out) { assert(p); *out = 800000; }
int research_days(u64 p) { assert(p); return 0; }
u8 fleet_project(u64 p) { assert(p); return 0; }

u64 coordinate(u64 object) { assert(object); return object; }
u64 resolve(int type, u32 target) {
    assert(type == 2 && target == 0);
    return planet;
}

void stage27(u64 fleet, u64 ship, u64 sys) {
    auto l = entry(Leader, 1, 0x930);
    put(vec(country, 0x2b50, 1, 4), 1u);
    auto cls = definition("envoy");
    put(l + 0xe0, cls);
    put(cls + 0x1a8, 0x2000u);
    put(l + 0x108, 44);
    put(l + 0xf0, i64(9876543210));
    put(l + 0x748, 8);
    put(l + 0x74c, 2);
    put(l + 0x114, 5);
    auto trait = definition("trait_one");
    put(vec(l, 0x770, 1, 8), trait);
    auto opts = vec(l, 0x758, 3, 8);
    put(opts, trait);
    put(opts + 16, definition("trait_two"));
    auto fc = entry(Contact, 2, 0x330);
    put(fc + 0x30, empty);
    put(fc + 0x34, 1u);
    put(fc + 0x38, definition("02"));
    put(fc + 0x50, -3);
    put(fc + 0x54, 9);
    put(fc + 0x58, i64(5555555555));
    put(fc + 0x320, u8(1));
    put(fc + 0xc8, trait);
    put(fc + 0x274, 19u);
    auto network = entry(Network, 0, 0x180);
    put(vec(country, 0x30c8, 1, 4), 0u);
    put(network + 0x1c, 2u);
    put(network + 0x20, 1u);
    put(vec(network, 0x38, 1, 4), 14u);
    put(vec(network, 0x68, 1, 4), 18u);

    auto gov = alloc(0xb0);
    put(country + 0x1db0, gov);
    put(gov + 8, country);
    auto agenda = definition("agenda_test");
    put(agenda, alloc(16));
    put(ptr(agenda) + 8, u64(predicate));
    put(planet, alloc(16));
    put(ptr(planet) + 8, u64(coordinate));
    put(gov + 0x60, agenda);
    put(gov + 0x68, i64(75 * scale));
    put(gov + 0x88, 3);
    put(vec(gov, 0x98, 1, 8), definition("council_type"));
    auto cd = vec(gov, 0x78, 1, 16);
    put(cd, day_one + 720);
    put(cd + 8, agenda);
    auto modifier = definition("modifier");
    put(agenda + 0x200, modifier);
    auto m = vec(country, 0x1eb0, 1, 0x28);
    put(m + 8, modifier);
    put(m + 0x10, 12);
    put(base + 0x3357ae8, alloc(0x400));
    put(global(0x3357ae8) + 0x3c8, modifier);
    auto relic = definition("r_test");
    put(country + 0x3558, relic);
    put(vec(country, 0x3500, 1, 8), relic);
    auto usage = vec(country, 0x35d8, 2, 0x40) + 0x40;
    put(usage, u8(1));
    put(usage + 1, u8(1));
    put(usage + 4, 4);
    put(usage + 8, day_one + 48);
    auto edict = vec(country, 0x2cb8, 2, 0x20);
    put(edict + 0x10, definition("edict_test"));
    put(edict + 8, day_one + 240);
    put(edict + 12, day_one);
    put(edict + 0x30, definition("permanent"));
    put(edict + 0x38, u8(1));

    auto visited = vec(country, 0x30, 2, 4);
    put(visited, 0u);
    put(visited + 4, 2u);
    put(vec(country, 0x48, 3, 1) + 2, u8(3));
    auto anomaly = definition("anomaly_test");
    put(planet + 0x580, anomaly);
    put(anomaly + 0x98, 6);
    auto order = alloc(0x38);
    put(fleet + 0x2c8, order);
    put(fleet + 0x1278, u8(1));
    put(order, base + 0x25c6d58);
    put(order + 0x18, 0x2d19u);
    put(order + 0x30, i64(250000));
    auto second = entry(Fleet, 2, 0x1290);
    put(entry(Fleet, 3, 0x1280) + 0x448, 2u);
    put(entry(Ship, 1, 0x1050) + 0xa58, 2u);
    put(entry(Ship, 2, 0x1050) + 0xa58, 3u);
    for (u32 index = 0; index < 3; ++index) {
        auto station = entry(Starbase, index, 0x898);
        put(station + 0x98, index);
        put(station + 0x890, definition(index ? "starbase_level_outpost" : "starbase_level_starport"));
        auto system = index ? entry(System, index, 0x680) : sys;
        put(vec(system, 0x630, 1, 4), index);
    }
    auto collect = alloc(0x38);
    put(second + 0x2c8, collect);
    put(collect, base + 0x2588860);
    put(collect + 0x28, 42u);
    put(collect + 0x30, i64(123456));
    auto projects = vec(country, 0x2990, 4, 8);
    for (int i = 0; i < 4; ++i) {
        auto p = alloc(0x200);
        put(projects + 8*i, p);
        put(p + 0x1c, 41 + i);
        put(p + 0x1c8, i < 2 ? 1 : i == 2 ? 0 : 2);
        put(p + 0x20, -1);
        put(p + 0x30, empty);
        put(p + 0x40, i ? 2 : 4);
        put(p + 0x4c, u8(i ? 1 : 0));
        if (i == 2) continue;
        auto def = definition("project_test");
        put(p + 0x28, def);
        put(def + 0x618, u8(1));
        put(def + 0x9fa, u8(1));
        put(def + 0xb8, i64(50000));
    }
    auto research = vec(country, 0x1b20, 1, 0x28);
    put(research + 0x20, 41u);
    put(research + 0x10, i64(340001));
    put(research + 0x24, day_one);
    auto incoming = vec(country, 0x1dd0, 4, 0x10);
    for (int i = 0; i < 3; ++i) {
        auto act = alloc(0x50);
        put(incoming + 16*i + 8, act);
        put(act + 0x20, i == 1 ? 0u : 2u);
        put(act + 0x24, i == 1 ? 2u : 0u);
        put(act + 0x28, i == 2 ? 3 : 1);
        put(act + 0x30, u64(0xfedcba9800000000ULL));
        put(act + 0x38, day_one + 72);
        put(act + 0x48, u8(1));
        put(act + 0x40, alloc(0x90));
        put(ptr(act, 0x40) + 0x88, i == 1 ? 0x33bau : 0x2d80u);
    }

    auto w = entry(War, 1, 0x130);
    auto counterpart = entry(Country, 2, 0x4000);
    auto relation = alloc(0x128);
    put(vec(country, 0x3058, 1, 8), relation);
    put(relation + 12, 2u);
    put(relation + 0x120, 8u);
    auto inbox = vec(counterpart, 0x1dd0, 2, 0x10);
    auto deal = [](u64 slot, u32 actor, u32 recipient, u64 pid) {
        auto a = alloc(0x2b0);
        put(slot + 8, a);
        put(a, base + 0x25aa7d0);
        put(a + 0x20, actor);
        put(a + 0x24, recipient);
        put(a + 0x28, 1);
        put(a + 0x30, pid);
        put(a + 0x40, alloc(0x90));
        put(ptr(a, 0x40) + 0x88, 0x3081u);
        put(a + 0x299, 10);
        put(a + 0x2a8, empty);
        for (auto offset : {0x68, 0x180}) {
            auto leg = a + offset;
            put(leg + 8, offset == 0x68 ? actor : recipient);
            put(leg + 12, offset == 0x68 ? recipient : actor);
            for (auto pos : {0xc0, 0xe0}) {
                auto table = alloc(16);
                put(leg + pos, table);
                auto values = vec(table, 0, 1, 8);
                if (offset == 0x68 && pos == 0xc0) put(values, i64(150 * scale));
                if (offset == 0x180 && pos == 0xe0) put(values, i64(2 * scale));
            }
        }
        return a;
    };
    auto mixed = deal(incoming + 48, 2, 0, 0x100000002ULL);
    put(mixed + 0x180 + 0x105, u8(1));
    put(mixed + 0x68 + 0x6c, 1);
    put(mixed + 0x68 + 0x108, 1u);
    put(mixed + 0x180 + 0x110, u64(1));
    auto reserved = deal(inbox, 0, 2, 0x200000002ULL);
    put(reserved + 0x68 + 0x106, u8(1));
    deal(inbox + 16, 1, 2, 0x300000002ULL); // Another country's offer is private.
    auto messages = vec(game_ptr, 0x288, 7, 8);
    auto ending = alloc(0xc00);
    put(messages + 6 * 8, ending);
    put(ending + 0x18, definition("DIPLO_ACTION_OFFER_PEACE"));
    put(ending + 0xb0, 98u);
    put(ending + 0xb8, day_one);
    auto loc = definition("WAR_END_STATUS_QUO");
    std::memcpy((void*)(ending + 0x30), (void*)(loc + 0x20), 32);
    for (int i = 0; i < 6; ++i) {
        auto m = alloc(0xc00), a = alloc(0x68);
        put(messages + 8 * i, m);
        put(m + 0x10, i == 2 ? 1u : 0u);
        put(m + 0x18, definition(i == 1 ? "DIPLO_ACTION_OFFER_PEACE" : "DIPLO_ACTION_OFFER_TRADE_DEAL"));
        put(m + 0xb8, day_one);
        put(m + 0xb4, i == 3 ? day_one : day_one + 24);
        put(m + 0x398, a);
        put(a, base + (i == 1 ? 0x25aab20 : 0x25aa7d0));
        put(a + 0x20, i == 4 ? 1u : 0u);
        put(a + 0x24, 2u);
        put(a + 0x28, i == 5 ? 1 : i == 1 ? 3 : 2);
        put(a + 0x30, u64(0x400000002ULL + i));
        put(a + 0x40, alloc(0x90));
        put(ptr(a, 0x40) + 0x88, i == 1 ? 0x2d80u : 0x3081u);
        put(a + 0x60, 1u);
    }
    put(vec(w, 0x88, 1, 0x18) + 8, 0u);
    put(vec(w, 0xa0, 1, 0x18) + 8, 2u);
    put(w + 0x118, i64(11000));
    put(w + 0x120, i64(22000));
    put(w + 0xc8, day_one);
    put(w + 0xd8, definition("wg_a"));
    put(w + 0xf8, definition("wg_b"));
    put(w + 0x110, u8(1));
    put(vec(w, 0xb8, 1, 0x70) + 0x5c, 2);
    auto army = entry(Army, 1, 0x2d0);
    auto troops = vec(country, 0x2b68, 2, 4);
    put(troops, 1u);
    put(troops + 4, 0x01000001u); // Stale generation.
    put(ship + 0xb28, 1u);
    put(army + 0x138, definition("assault"));
    put(army + 0x140, i64(424242));
    put(army + 0x148, i64(500000));
    put(army + 0x158, i64(300000));
    put(army + 0x2c1, u8(1));
    auto faction = entry(Faction, 1, 0x240);
    put(faction + 0x20, definition("party"));
    put(faction + 0x48, i64(10000));
    put(faction + 0x50, i64(123456));
    put(faction + 0x58, i64(30000));
    put(vec(faction, 0xc0, 1, 4), 5u);
    put(faction + 0x230, 27);
    put(faction + 0x234, -1);
    auto claims = vec(sys, 0x618, 2, 0x18);
    put(claims + 8, 2u);
    put(claims + 0x10, 9);
    put(claims + 0x28, 3);
    auto policy = vec(country, 0x2038, 1, 0x20);
    put(policy + 8, definition("policy_test"));
    put(policy + 0x10, definition("option"));
    put(policy + 0x18, day_one);
    put(base + 0x335abcc, 7);
    auto card = entry(Focus, 0, 0x28);
    put(vec(country, 0x3b60, 1, 4), 0u);
    put(card + 0x18, definition("task"));
    put(card + 0x20, u8(1));
    auto category = definition("category");
    auto priority = vec(country, 0x3c18, 1, 0x18);
    put(priority + 8, category);
    put(country + 0x3c38, priority);
    auto reward = vec(country, 0x3c50, 1, 0x40);
    put(reward + 0x10, category);
    auto stage = definition("second");
    put(reward + 0x30, stage);
    put(reward + 0x38, 6);
    auto stages = vec(reward, 0x20, 2, 0x18);
    put(stages + 0x20, stage);
    put(stages + 0x28, 7);
    put(stage + 0xe8, 20);
}

template<class... Args> std::string run(int expected, u32 cmd, Args... args) {
    std::vector<u8> buf(128 + Snapshot::scratch_size(cmd));
    Job j;
    j.deadline = GetTickCount64() + 5000;
    j.code = buf.data();
    j.command = cmd;
    auto add = [&](auto v) { put(u64(j.code) + j.size, v); j.size += sizeof(v); };
    add(game_ptr); add(app_ptr); add(global(pools[Country].rva)); add(country);
    (add(args), ...);
    auto rc = execute(j);
    CloseHandle(j.done);
    if (rc != expected) std::fprintf(stderr, "cmd %u status %d expected %d\n", cmd, rc, expected);
    assert(rc == expected);
    if (!rc) assert(j.used == j.json.size());
    return j.json;
}
void contains(const std::string& data, const char* part) {
    if (data.find(part) == std::string::npos) {
        std::fprintf(stderr, "missing %s in %s\n", part, data.c_str());
        std::abort();
    }
}

int normal_frames = 0, game_updates = 0;
void normal_frame(u64 idler, bool update) {
    assert(idler == app_ptr);
    if (pumping) assert(!update && game_updates == 4);
    ++normal_frames;
}
void update_game(u64 app) {
    assert(app == ptr(app_ptr, 0x140) && pumping);
    ++game_updates;
    // The session can cross midnight here, before CheckTick. Still post
    // that frame's tick just as the original idler would.
    if (game_updates == 2) put(game_ptr + 0xc0, day_one + 24);
    if (game_updates == 4) put(game_ptr + 0x18c, 1);
}
bool next_tick(u64 idler, float) {
    assert(idler == app_ptr && pumping);
    if (game_updates == 3) put(game_ptr + 0x18c, 1);
    return true;
}

void test_render_mode() {
    auto app = alloc(0x500);
    put(game_ptr, base + 0x2537ff0);
    put(base + 0x335a3d0, app_ptr);
    put(app_ptr, base + idler_table);
    put(app_ptr + 0x140, app);
    put(app, base + 0x2531000);
    put(app + 8, app_ptr);
    put(base + idler_table + 0x110, base + 0xa388c0);
    put(base + idler_table + 0xa8, base + 0x3d0e00);
    put(base + smoothing, u8(1));
    run(Invalid, ProfileHeap); // Outside the private DX11 lab.
    run(Invalid, ShareSources);
    run(Invalid, ProfileHeap, u8(0));
    run(Invalid, RenderMode, u8(1));  // unknown draw function
    put(base + idler_table + 0x130, base + 0xa3b140);
    put(app_ptr + 0x594, u8(0));
    run(Invalid, RenderMode, u8(1));
    put(app_ptr + 0x594, u8(1));
    put(base + 0x335a378, u64(1));
    run(Invalid, RenderMode, u8(1));
    put(base + 0x335a378, u64(0));
    run(Invalid, RenderMode, u8(2));
    run(Invalid, RenderMode, u8(3)); // unknown frame method
    put(base + idler_table + 0x58, base + 0x3cfb90);
    run(Invalid, RenderMode, u8(7));
    run(0, RenderMode, u8(3));
    assert(ptr(ptr(app_ptr), 0x58) == u64(simulation_frame));
    Job j;
    j.deadline = GetTickCount64() + 5000;
    j.command = RunUntil;
    j.advance = std::make_unique<Advance>(j);
    auto& a = *j.advance;
    a.game = game_ptr;
    a.app = app_ptr;
    a.db = global(pools[Country].rva);
    a.phase = Advance::Running;
    a.flags = Advance::OnEvent;
    a.last_checked_raw = day_one;
    main_tid = GetCurrentThreadId();
    pending = &j;
    put(app_ptr + 0x590, 4);
    simulation_frame(app_ptr, true); // paused
    put(app_ptr + 0x594, u8(0));
    simulation_frame(app_ptr, true); // free-running request
    a.flags = Advance::PauseOnStop;
    simulation_frame(app_ptr, true); // UI must apply automatic pauses
    a.flags |= Advance::OnEvent;
    simulation_frame(app_ptr, false);
    simulation_frame(app_ptr, true);
    assert(game_updates == 2 && !pumping);
    a.last_checked_raw += 24;
    simulation_frame(app_ptr, true);
    assert(game_updates == 3 && j.refs == 1);
    put(game_ptr + 0x18c, 0);
    simulation_frame(app_ptr, true);
    assert(game_updates == 4 && normal_frames == 5 && !pumping);
    pending = nullptr;
    simulation_frame(app_ptr, true);
    assert(normal_frames == 6);
    CloseHandle(j.done);
    put(game_ptr + 0x18c, 0);
    put(game_ptr + 0xc0, day_one);
    put(app_ptr + 0x594, u8(1));
    put(app_ptr + 0x590, 0);
    main_tid = 0;
    contains(run(0, RenderMode, u8(0)), "\"simulation_steps\":3");
    assert(ptr(app_ptr) == base + idler_table && byte(base, smoothing) == 1);
    cpu_lab = true;
    put(app_ptr + 0x5d0, u8(1));
    run(Yield, RenderMode, u8(3));
    run(Invalid, RenderMode, u8(2));
    assert(!render_owner && ptr(app_ptr) == base + idler_table);
    put(base + 0x335a378, u64(1));
    run(Invalid, RenderMode, u8(3));
    put(base + 0x335a378, u64(0));
    put(app_ptr + 0x5d0, u8(0));
    run(0, RenderMode, u8(3));
    put(base + 0x33660d8, u64(0x1234567800000009ull));
    lab_calendar.sample(day_one+24);
    assert(lab_calendar.used == 1);
    contains(run(0, RenderMode, u8(0)), "\"day_rng\":[[62808024,9,305419896]]");
    lab_calendar.sample(day_one+48);
    assert(!lab_calendar.enabled && lab_calendar.used == 1);
    run(0, RenderMode, u8(7));
    contains(run(0, RenderMode, u8(0)), "\"single_step\":true");
    run(0, RenderMode, u8(3));
    assert(!lab_calendar.single_step);
    contains(run(0, RenderMode, u8(0)), "\"day_rng\":[]");
    cpu_lab = false;
    for (u8 initial : {1, 0}) {
        put(base + smoothing, initial);
        run(0, RenderMode, u8(1));
        run(Invalid, RenderMode, u8(1));
        assert(byte(base, smoothing) == 0);
        assert(ptr(ptr(app_ptr), 0x58) == base + 0x3cfb90);
        assert(ptr(ptr(app_ptr), 0x110) == base + 0xa388c0);
        assert(ptr(ptr(app_ptr), 0x130) == u64(skip_draw));
        skip_draw(app_ptr, false);
        contains(run(0, RenderMode, u8(0)), "\"skipped_draws\":1");
        assert(ptr(app_ptr) == base + idler_table && byte(base, smoothing) == initial);
    }
    run(0, RenderMode, u8(1));
    put(app_ptr, u64(42)); // never overwrite a different table during cleanup
    assert(restore_draw() == Memory && ptr(app_ptr) == 42);
    put(app_ptr, u64(0));
    put(app_ptr + 0x140, u64(0));
    put(game_ptr, u64(0));
    put(base + 0x335a3d0, u64(0));
}
}
static unsigned section_calls=0;
static void close_section(u64 p) {
    assert(!section_calls && byte(p,8)==1);
    put(p+8,u8(0));
    ++section_calls;
}
static void delete_section(u64 p,int release) {
    assert(section_calls==1 && !byte(p,8) && release==1);
    ++section_calls;
}
static uintptr_t host_function(uint32_t rva) {
    ++calls;
    switch (rva) {
        case 0x303740: return u64(local_country);
        case 0xc80fe0: return u64(retire_owner);
        case 0x7366c0: return u64(close_section);
        case 0x735af0: return u64(delete_section);
        case 0x7a18f0: return u64(seat_factory<0x25883d8>);
        case 0x7a1950: return u64(seat_factory<0x2588268>);
        case 0x78d950: case 0x78dd20: return u64(seat_valid);
        case 0x1caf90: case 0x1cafd0: return u64(seat_free);
        case 0x3cfb90: return u64(normal_frame);
        case 0x1dda70: return u64(update_game);
        case 0xa44a00: return u64(next_tick);
        case 0xd965c0: return u64(negative);
        case 0xd899a0: return u64(fleet_limit);
        case 0x8f59c0: return u64(army_power);
        case 0x6f7cd0: case 0x997d90: case 0xd952e0: case 0x906e90: return u64(predicate);
        case 0xd95290: return u64(negative);
        case 0x4e6da0: return u64(agenda_target);
        case 0x8071a0: return u64(fund);
        case 0x823080: return u64(perk_slots);
        case 0x806400: return u64(upkeep);
        case 0x517530: return u64(tradition_price);
        case 0x84f840: return u64(recruit_price);
        case 0x805eb0: return u64(edict_price);
        case 0x84a150: return u64(edict_upkeep);
        case 0x6e9c20: return u64(current_level);
        case 0x6ea650: return u64(max_level);
        case 0x7d0710: return u64(accept);
        case 0x9ef000: return u64(occupation);
        case 0x92ef70: return u64(resolve);
        case 0x905cf0: return u64(cost);
        case 0x90d210: return u64(threshold);
        case 0x90d0b0: return u64(research_days);
        case 0x906f60: return u64(fleet_project);
        case 0x7c5940: return u64(loyalty);
        case 0xbfdf40: return u64(cooldown);
        case 0xb3cf90: return u64(cohesion);
        case 0x812610: return u64(naval);
        case 0x812220: return u64(leaders);
        case 0x9b66b0: return u64(cap);
        case 0x85c780: return u64(research_price);
        case 0xdec860: return u64(capacity);
        case 0xf013a0: return u64(ascend_cost);
        case 0xef29a0: return u64(built);
        case 0x4c9ea0: return u64(skip_cap);
        case 0xded190: return u64(type_cap);
        case 0xed0190: return u64(by_type);
        case 0x459d40: return u64(factor);
        case 0x1369040: return u64(pop_accounts);
        case 0x45c3c0: case 0x45d2e0: return u64(output);
        case 0x776190: return u64(deposit);
        case 0x7897a0: case 0x2981c0: case 0x46e5a0: case 0x789c80: return u64(factory);
        case 0xbccfd0: case 0x9da3a0: case 0xb1fda0: case 0xbd4f30: return u64(price);
        case 0xbdbd90: return u64(days);
        case 0xbcd260: return u64(district_speed);
        case 0x4cc120: return u64(district_work);
        case 0x21ecddc: return u64(release_product);
        default: std::fprintf(stderr, "unexpected call %x\n", rva); std::abort();
    }
}

static void verify_owner_lifetime() {
    World w{};
    w.game=game_ptr;
    w.idler=app_ptr;
    auto dummy=alloc(0x618);
    active_owner=alloc(0x618);
    put(base+0x3358df8,dummy);
    put(dummy,base+0x252dc88);
    put(base+0x252dd10,base+0x16e4b0);
    put(base+0x25bf310,base+0xc80fe0);
    put(base+0x25bf398,base+0x1c9600);
    put(base+0x258c188,base+0x7ab690);
    put(country,base+0x258c188);
    put(country+0x1fa8,active_owner);
    put(active_owner,base+0x25bf310);
    auto writer=alloc(0x80);
    put(app_ptr+0x1080,writer);
    auto sample=[&](u32 mode) {
        lab_owners={};
        lab_owners.mode=mode;
        std::string buf;
        JsonWriter out{buf};
        out.obj();
        return lab_owners.capture(w,out);
    };
    assert(sample(1)==Invalid); // no back-reference
    put(active_owner+0x320,country);
    put(writer+0x68,u8(1));
    assert(sample(1)==Invalid);
    put(writer+0x68,u8(0));
    assert(sample(4)==0 && lab_owners.count==1 && !owner_deletes);
    assert(sample(1)==0 && owner_deletes==1 && ptr(country,0x1fa8)==dummy);
    assert(sample(1)==Invalid && owner_deletes==1);
    lab_owners={};
    put(country,u64(0));
    put(country+0x1fa8,u64(0));
    put(app_ptr+0x1080,u64(0));
    put(base+0x3358df8,u64(0));
    calls=0;
}

static void verify_section_lifetime() {
    auto saved=global(pools[Ship].rva);
    put(base+pools[Ship].rva,u64(0));
    auto ship=entry(Ship,1,0x1120);
    auto list=vec(ship,0xa70,1,8);
    put(ship+0xa78,1u);
    auto section=alloc(136);
    put(list,section);
    put(section,base+0x2581e88);
    put(section+8,u8(1));
    put(section+0x80,1u);
    auto children=vec(section,0x58,2,8);
    put(section+0x60,2u);
    auto weapon=alloc(208);
    put(weapon,base+0x25819d8);
    put(children,weapon);
    put(children+8,weapon);
    std::string text;
    JsonWriter out{text};
    out.obj();
    ShipStudy study;
    assert(!study.capture(out) && study.bad==2);
    put(weapon+0x60,section);
    assert(!study.capture(out) && study.duplicates==1);
    put(section+0x64,1u);
    assert(study.capture(out) && study.counts[1]==1);
    put(base+0x2581e88,base+0x735af0);
    put(base+0x25819d8,base+0x72a2c0);
    put(base+0x2581950,base+0x28d120);
    put(base+0xdb852b,u8(0xe8));
    put(base+0xdb852c,u32(0x7366c0-0xdb8530));
    Tables t;
    put(ship+0x18,0x1000001u);
    assert(study.retire(t,out)==Invalid && !section_calls);
    put(ship+0x18,1u);
    put(weapon+0x60,u64(0));
    assert(study.retire(t,out)==Invalid && !section_calls);
    put(weapon+0x60,section);
    assert(study.retire(t,out)==0 && section_calls==2 && !id(ship,0xa7c) && !ptr(list));
    assert(study.retire(t,out)==Invalid && section_calls==2);
    put(base+pools[Ship].rva,saved);
}

static void verify_pool_samples() {
    auto f=entry(Fleet,1,0x100);
    entry(Ship,0,0x100);
    entry(Template,2,0x100);
    auto db=global(pools[Fleet].rva);
    put(db+0x2c,3u);
    put(ptr(db,0x18)+3*16,2u);
    auto& trace=lab_calendar;
    trace.begin();
    trace.enabled=true;
    assert(trace.complete && trace.series[0][0].head==3 && trace.series[0][0].next==2);
    put(f+0x30,0x1000001u);
    put(base+0x33660d8,8u);
    trace.delta(2,false);
    trace.delta(7,true);
    trace.sample(day_one+24);
    assert(trace.complete && trace.changes==1 && trace.events[0].pool==0);
    assert(trace.events[0].before==1 && trace.events[0].after==0x1000001u);
    assert(trace.phase[0].updates==6 && trace.phase[0].checks==1);
    assert(trace.series[0][0].occupied!=trace.series[1][0].occupied);
    trace.begin();
    assert(!trace.changes && !trace.used && !trace.phase[0].updates);
    put(f+0x30,2u); // wrong slot number
    trace.sample(day_one+24);
    assert(!trace.complete);
    trace.enabled=false;
    for(auto k:LabCalendar::tracked) put(base+pools[k].rva,u64(0));
    put(base+0x33660d8,0u);
}

static void verify_source_views() {
    ResourcePages pool;
    pool.backing=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,
        0,ResourcePages::span,nullptr);
    assert(pool.backing);
    u64 buffers[ResourcePages::slots+1][3]{};
    for (auto& v:buffers) {
        assert(pool.assign(u64(v)));
        assert(v[0] && v[1]==0x1b0000001bull && !ptr(v[0]) && !ptr(v[0],208));
    }
    auto& first=*(ResourcePages::Group*)buffers[0][2];
    assert(first.live==288 && first.view && pool.current->live==1);
    put(buffers[0][0],u64(17));
    assert(ptr(buffers[0][0])==17 && !ptr(buffers[288][0]) && !ptr(buffers[1][0]));
    assert(!pool.drop(first,u64(&pool)));
    for (auto& v:buffers) assert(pool.drop(*(ResourcePages::Group*)v[2],v[0]));
    assert(pool.released==pool.issued && pool.unmapped==2 && !pool.current);
    assert(pool.assign(u64(buffers[0])) && !ptr(buffers[0][0]));
    assert(pool.drop(first,buffers[0][0]));
    CloseHandle(pool.backing);
    auto census=(HeapCensus*)VirtualAlloc(nullptr,sizeof(HeapCensus),MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    assert(census);
    u64 selected[]={0x20000,0x21000,0x23000};
    assert(census->overlap(0x20100,30)==30);
    census->selected=selected; census->selected_count=3;
    assert(census->overlap(0x1fff0,32)==16);
    assert(census->overlap(0x20100,0x4000)==0x2f00);
    assert(census->overlap(0x22000,4096)==0);
    assert(census->overlap(0x23ff0,32)==16);
    assert(census->overlap(0x24000,4096)==0);
    VirtualFree(census,0,MEM_RELEASE);
    Text a=" file: aaa.txt line: 19", b=" file: bbb.txt line: 2", c=" file: ccc.txt line: 21";
    assert(source_format(a) && !source_format("not a script location"));
    HANDLE backing=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,8192,nullptr);
    assert(backing);
    LocalView stage{(u8*)MapViewOfFile(backing,FILE_MAP_WRITE,0,0,8192)};
    LocalView x{(u8*)MapViewOfFile(backing,FILE_MAP_COPY,0,0,8192)};
    LocalView y{(u8*)MapViewOfFile(backing,FILE_MAP_COPY,0,0,8192)};
    CloseHandle(backing);
    assert(x.p && y.p && stage.p);
    SourceStream writer,reader;
    new (stage.p) std::atomic<u32>(4096);
    writer.publisher=true;
    writer.staging=reader.staging=stage.p;
    reader.cache=(SourceStream::Lookup*)VirtualAlloc(nullptr,sizeof(SourceStream::Lookup),
        MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE);
    assert(reader.cache);
    assert(!reader.place(a));
    auto aa=writer.place(a);
    auto bb=writer.place(b);
    auto cc=writer.place(a);
    assert(aa==4096 && bb>aa && cc>bb);
    assert(reader.place(b)==bb);
    assert(reader.place(a)==cc);
    assert(reader.place(a)==aa);
    assert(reader.place(a)==0);
    assert(reader.place(c)==0);
    auto dd=writer.place(c);
    assert(reader.place(c)==dd);
    assert(!std::memcmp(reader.staging+dd,c.data(),c.size()+1));
    x.p[aa]='X';
    assert(y.p[aa]==' ' && x.p[cc]==' ' && stage.p[aa]==' ');
    writer.cursor=SourceStream::limit-1;
    assert(!writer.place(a));
    VirtualFree(reader.cache,0,MEM_RELEASE);
}

int main(int argc, char** argv) {
    {
        Job j;
        World w{2, 3, 4, 5, 6, 7};
        assert(!stable_candidate(j, w, 15, true));
        assert(!stable_candidate(j, w, 15, true));
        assert(!stable_candidate(j, w, 19, true));
        assert(stable_candidate(j, w, 21, true));
        assert(!stable_candidate(j, w, 20, true));
        assert(j.valid_frames == 1);
        ++w.country;
        assert(!stable_candidate(j, w, 22, true));
        assert(j.valid_frames == 1);
        ++w.generation;
        assert(!stable_candidate(j, w, 23, true));
        assert(!stable_candidate(j, w, 24, true));
        assert(stable_candidate(j, w, 25, true));
        ++w.game;
        assert(!stable_candidate(j, w, 26, false));
        assert(stable_candidate(j, w, 28, false));
    }
    verify_source_views();
    base = u64(image.data());
    cursor = base + 0x1000;
    game_ptr = alloc(0x600);
    app_ptr = alloc(0x1100);
    put(base + 0x3359b98, game_ptr);
    put(base + 0x335a3d8, app_ptr);
    put(game_ptr + 0xc0, day_one);
    country = entry(Country, 0, 0x4000);
    put(country + 0x1ab0, country);
    put(country + 0x2af0, empty);
    put(country + 0x29e8, base + 0x24e8370); // vtable, never a mission array
    put(vec(country, 0x29f0, 1, 4), 12u);
    put(vec(country, 0x28f0, 1, 4), 12u);
    put(vec(country, 0x2920, 1, 1), u8(1));
    put(vec(country, 0x2908, 1, 1), u8(0));
    put(app_ptr + 0x594, u8(1));
    Drain drain;
    check_seat_ownership();
    verify_owner_lifetime();
    verify_pool_samples();
    verify_section_lifetime();
    assert(calls==2 && section_calls==2);
    calls=0;
    assert(drain.settled(734, 733));
    assert(!drain.settled(740, 737));
    assert(!drain.settled(740, 738));
    assert(drain.settled(740, 739));
    assert(!drain.settled(81, 7));
    assert(drain.settled(81, 7)); // stable offset, no permanent wait
    test_render_mode();
    assert(calls == normal_frames + 2 * game_updates - 1); // one event uses the native frame tail
    calls = 0; // snapshot tests below must make no engine calls
    auto energy = definition("energy", 0x3357ad8);
    put(global(0x3357ad8) + 0xe8, energy);
    definition("official", 0x3357a08);
    building = definition("lab");
    auto fleet = entry(Fleet, 0, 0x1290);
    put(fleet + 0x458, definition("indiscriminate"));
    put(fleet + 0x1268, 0x3180u);
    put(fleet + 0x1280, u8(6));
    auto defaults = vec(country, 0x39e0, 1, 32);
    put(defaults + 0x18, 6u);
    auto key = vec(defaults, 8, 1, 48);
    std::memcpy((void*)(key + 16), "SURVEY", 6);
    put(key + 32, u64(6));
    put(key + 40, u64(15));
    auto archive = alloc(0xf0);
    put(country + 0x2f78, archive);
    put(archive + 0xe8, u8(1));
    auto positions = vec(vec(archive, 0x28, 1, 24), 8, 3, 4);
    put(positions, empty);
    put(positions + 4, 2u);
    put(positions + 8, 1u);
    put(entry(Exhibit, 2, 0x30) + 0x14, 7u);
    put(entry(Exhibit, 1, 0x30) + 0x18, u32(0x102));
    put(entry(Exhibit, 3, 0x30) + 0x28, definition("prism"));
    put(vec(archive, 0x40, 1, 4), 3u);
    auto contract = entry(Contract, 1, 0x260);
    put(contract + 0x18, definition("research"));
    put(contract + 0x190, empty);
    put(contract + 0x258, 4u);
    auto other_contract = entry(Contract, 2, 0x260);
    put(other_contract + 0x190, 2u);
    put(other_contract + 0x194, 3u);
    assert(fleet - base <= image.size() - 0x1290);
    auto set_combat_count = [&](u32 count) {
        std::memcpy(image.data() + (fleet - base) + 0x7b4, &count, sizeof count);
    };
    put(fleet + 0x808, day_one + 24);
    put(fleet + 0x7b0, 2u); // capacity retained after combat
    assert(!in_combat(fleet));
    set_combat_count(2);
    assert(in_combat(fleet));
    set_combat_count(0);
    assert(!in_combat(fleet));
    put(fleet + 0x1288, i64(1200000));
    auto ship = entry(Ship, 0, 0x1050);
    auto owned = vec(country, 0x3178, 2, 32);
    put(owned + 8, 0u);
    put(owned + 40, 2u);
    put(vec(fleet, 0x320, 1, 4), 0u);
    put(ship + 0x1010, i64(235000));
    put(ship + 0xad0, i64(150000));
    put(ship + 0x510, 4096u);
    auto nodes = vec(fleet, 0x610, 2, 0x30);
    put(nodes + 0x20, 17u);
    put(nodes + 0x38, i64(-125000));
    put(fleet + 0x620, day_one + 47);
    auto visible = entry(Fleet, 1, 0x1080);
    put(vec(country, 0x1f78, 1, 4), 1u);
    put(visible + 0x620, day_one + 240);
    put(visible + 0x107c, day_one + 72);
    colony = entry(Colony, 0, 0x1218);
    planet = entry(Planet, 0, 0xe20);
    put(colony + 0x1210, 8u);
    put(planet + 0xe1c, 0x40u);
    put(vec(country, 0x2b80, 1, 4), 0u);
    put(vec(colony, 0x38, 1, 4), 0u);
    job_ptr = entry(PopJob, 0, 0x220);
    put(job_ptr + 0x18, definition("miner"));
    put(job_ptr + 0xf8, i64(250000));
    put(job_ptr + 0x100, i64(300000));
    put(job_ptr + 0x110, i64(300000));
    auto residents = vec(colony, 0x10b8, 2, 4);
    auto pop_refs = vec(colony, 0x20, 2, 4);
    put(colony + 0x1150, 300);
    for (u32 i = 0; i < 2; ++i) {
        put(residents + 4*i, 11u + i);
        put(pop_refs + 4*i, i);
        auto group = entry(PopGroup, i, 0x3d8);
        put(group + 0x198, 11u + i);
        put(group + 0x3d0, 100u * (i+1));
    }
    put(vec(job_ptr, 0x148, 1, 8), 0u);
    for (int i = 0; i < 3; ++i) {
        auto t = colony + 0x1000 + 32*i;
        put(t, t+8);
        put(vec(t+8, 0, 1, 8), i64(i == 2 ? -50000 : 100000 + 50000*i));
    }
    put(vec(colony, 0x88, 1, 4), 0u);
    district = definition("mine");
    put(entry(District, 0, 0x1d0) + 0x20, district);
    auto fed = entry(Federation, 0, 0x180);
    put(vec(fed, 0x98, 1, 4), 0u);
    auto prog = alloc(0x300);
    put(fed + 0x80, prog);
    put(prog + 8, 2);
    auto category = definition("centralization", 0x3357760);
    put(category + 0x170, u8(1));
    auto law = definition("high");
    put(law + 0x370, category);
    put(law + 0x26c, 4);
    auto bucket = alloc(72);
    put(prog + 0x2e8, bucket);
    put(prog + 0x2f0, 1);
    put(prog + 0x2f4, 1);
    put(prog + 0x2f8, u8(1));
    put(bucket + 48 + 4, u8(1));
    put(bucket + 48 + 16, law);
    put(vec(prog, 0x2d0, 1, 16), law);
    auto vote = vec(country, 0x1e00, 1, 48);
    auto act = alloc(0x58);
    put(vote + 8, act);
    put(act, base + 0x25ab050);
    put(act + 0x30, u64(1)<<32);
    put(act + 0x48, u8(1));
    put(act + 0x50, law);
    put(act + 0x40, alloc(0x90));
    put(ptr(act, 0x40) + 0x88, 0x4135u);
    put(vec(vote, 0x20, 1, 16) + 12, 2);
    auto agr = entry(Agreement, 0, 0x120);
    put(agr + 0x1c, 1u);
    auto term = vec(agr, 0x70, 1, 16);
    put(term, definition("has_access"));
    put(term + 8, definition("yes_access"));
    auto rate = vec(agr, 0x88, 1, 16);
    put(rate, definition("resource_subsidies_basic"));
    put(rate + 8, i64(-15000));
    auto sys = entry(System, 0, 0x680);
    put(vec(sys, 0x558, 1, 4), 0u);
    put(vec(country, 0x1e18, 1, 16) + 12, 0u);
    put(vec(planet, 0x60, 1, 4), 0u);
    put(entry(Deposit, 0, 0x20) + 0x18, definition("d_energy"));
    tech = definition("tech_a");
    put(vec(country, 0x1ac0, 1, 0x28) + 0x10, tech);
    put(ptr(country, 0x1ac0) + 8, 2);
    put(vec(country, 0x1ad8, 1, 4), 0);
    put(vec(country, 0x1af0, 1, 0x28) + 0x18, tech);
    put(vec(country, 0x1bb0, 1, 8), tech);
    auto banked = vec(country, 0x1b50, 1, 0x10);
    put(banked, definition("tech_partial"));
    put(banked + 8, i64(36431999));
    if (argc == 2) std::puts(run(0, SnapState, u8(0), empty).c_str());
    stage27(fleet, ship, sys);
    auto state = run(0, SnapState, u8(0), empty);
    contains(state, "\"eta_days\":1");
    contains(state, "\"eta_days\":null");
    contains(state, "\"max_speed\":2.35");
    contains(state, "\"workforce\":2.5");
    contains(state, "\"balance_monthly\":{\"energy\":-0.5}");
    contains(state, "\"laws\":{\"centralization\":\"high\"}");
    contains(state, "\"proposal_id\":4294967296");
    contains(state, "\"resource_subsidies\":{\"basic\":-0.15}");
    contains(state, "\"has_access\":\"yes_access\"");
    assert(!calls);
    contains(state, "\"trait_options\":[\"trait_one\",\"trait_two\"]");
    contains(state, "\"claims\":{\"0\":3}");
    contains(state, "\"tech_progress\":{\"tech_partial\":364.31999}");
    contains(state, "\"transported_armies\":[1]");
    contains(state, "\"action_key\":\"action_offer_peace\"");
    std::puts(state.c_str());
    if (argc == 2) {
        std::puts(run(0, SnapState, u8(1), empty).c_str());
        auto file = std::fopen(argv[1], "wb");
        assert(file);
        std::fwrite(&base, 8, 1, file);
        std::fwrite(image.data(), 1, image.size(), file);
        std::fclose(file);
    }
    auto mission = alloc(0x78);
    put(fleet + 0x2c8, mission);
    put(mission, base + 0x25c6c00);
    put(mission + 0x18, 0x33a6u);
    put(mission + 0x28, 23u);
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":{\"colony_id\":23}");
    put(mission, base + 0x25c6eb0);
    put(mission + 0x18, 0x3540u);
    put(mission + 0x70, 42u);
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":{\"planet_id\":42,\"fleet_id\":23}");
    put(mission, base + 0x25c4420);
    put(mission + 0x18, 0x2d0eu);
    put(mission + 0x2c, u8(1));
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":{\"planet_id\":23}");
    put(mission + 0x2c, u8(2));
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":null");
    put(mission, base + 0x25b0928);
    put(mission + 0x18, 0x3335u);
    put(mission + 0x30, 1285u);
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":{\"planet_id\":1285}");
    put(mission, base + 0x25c7198);
    put(mission + 0x18, 0x3a9cu);
    put(mission + 0x48, 32u);
    put(mission + 0x4c, u8(2));
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":{\"starbase_id\":32}");
    put(mission + 0x4c, u8(1));
    contains(run(0, SnapState, u8(0), empty), "\"order_target\":null");
    put(fleet + 0x61c, -1);
    contains(run(0, SnapState, u8(0), empty), "\"path\":[]");
    vec(fleet, 0x610, 65, 0x30);
    contains(run(0, SnapState, u8(0), empty), "\"path_truncated\":true");
    run(Invalid, EvalDynamic, u8(0));
    run(Invalid, EvalDynamic, u8(5));
    run(Invalid, EvalDynamic, u8(2), u8(1));
    run(Invalid, EvalDynamic, u8(1), u64(0));
    run(Invalid, EvalDynamic, u8(2), 0x1000000u);
    run(Invalid, EvalDynamic, u8(3), u8(2), 0u, u64(1));
    run(Invalid, EvalDynamic, u8(3), u8(5), 0u, building);
    run(Invalid, EvalDynamic, u8(3), u8(0), 0u, u64(0));
    run(Invalid, EvalDynamic, u8(4), 0u, u8(2));
    run(Invalid, EvalDynamic, u8(4), 4u);
    auto bound = country;
    country = 0;
    run(Memory, EvalDynamic, u8(1));
    country = bound;
    assert(!calls);
    auto subject = entry(Country, 1, 0x4000);
    put(subject + 0x2af0, 0u);
    auto pool = alloc(0x40);
    put(country + 0x2f38, pool);
    put(pool, base + 0x2590a00);
    put(vec(pool, 0x28, 1, 4), 1u);
    auto policy = definition("map_the_stars", 0x3357678);
    auto quote = run(0, EvalDynamic, u8(6), policy);
    contains(quote, "\"cost\":{\"energy\":5.1}");
    contains(quote, "\"upkeep\":{\"energy\":4.25}");
    run(Invalid, EvalDynamic, u8(6), tech);
    auto empire = run(0, EvalDynamic, u8(1));
    contains(empire, "\"leader_hires\":[{\"leader_id\":1,\"cost\":{\"energy\":100.0}}]");
    contains(empire, "\"council_agenda_ready\":true");
    contains(empire, "\"council_agenda_target\":75.0");
    contains(empire, "\"available_envoys\":1");
    contains(empire, "\"edict_fund\":12500000");
    contains(empire, "\"ascension_perk_slots\":3");
    contains(empire, "\"edict_upkeep\":300000");
    contains(empire, "\"tradition_cost\":{\"energy\":300.0}");
    contains(empire, "\"can_upgrade\":true");
    contains(empire, "\"command_used\":12,\"command_limit\":24");
    contains(empire, "\"army_id\":1,\"army_power\":42.75");
    contains(empire, "\"max_level\":50");
    contains(empire, "\"can_accept\":true");
    contains(empire, "\"attacker_occupation_fraction\":12345");
    contains(empire, "\"defender_occupation_fraction\":45678");
    contains(empire, "\"fleet_completion_threshold\":800000");
    contains(empire, "\"research_days\":0");
    contains(empire, "\"fleet_project\":false");
    contains(empire, "\"monthly_loyalty\":0.75");
    contains(empire, "\"term_change_cooldown\":2");
    contains(empire, "\"cohesion_change\":-0.25");
    contains(empire, "\"max_naval_capacity\":82.0");
    contains(empire, "\"official\":3");
    contains(empire, "\"tech_a\":1.25");
    contains(run(0, EvalDynamic, u8(1), tech), "\"tech_a\":1.25");
    auto result = run(0, EvalDynamic, u8(2), 0u);
    contains(result, "\"ascension_cost\":{\"energy\":500.0}");
    contains(result, "\"cap\":7");
    contains(result, "\"produces\":{\"energy\":1.0}");
    contains(run(0, EvalDynamic, u8(4), 0u), "\"energy\":1.2");
    contains(run(0, EvalDynamic, u8(4), 0u, u8(1)), "\"energy\":1.2");
    constexpr struct Product { u8 kind; u32 vt, size, price, speed, work; } cases[] = {
        {0, 0x2585ba0, 0x20, 0xbd4f30, 0xbd4fe0, 0xbd5050},
        {1, 0x2585af0, 0x18, 0xbccfd0, 0xbcd260, 0xbcd2d0},
        {3, 0x2532ee8, 0x20, 0x9da3a0, 0x9dc360, 0x9dc540},
        {4, 0x2560d50, 0x28, 0xb1fda0, 0xb1fe60, 0xb1ffc0},
    };
    constexpr u32 registries[] = {0x3357a48, 0x3357aa8, 0, 0x3357428, 0x3357778};
    for (auto item : cases) {
        product_vt = item.vt;
        record_size = item.size;
        put(base + product_vt + 0x48, base + item.price);
        put(base + product_vt + 0x50, base + item.speed);
        put(base + product_vt + 0x58, base + item.work);
        auto quote = run(0, EvalDynamic, u8(3), item.kind, 0u, building);
        contains(quote, "\"build_days\":4.5");
        contains(quote, "\"cost\":{\"energy\":5.0}");
        auto db = alloc(0x68);
        put(base + registries[item.kind], db);
        put(vec(db, 0x58, 1, 8), building);
        auto batch = run(0, EvalDynamic, u8(7), item.kind, 0u, 0u, building,
                         item.kind, 0u, 0u, building);
        assert(batch == "[" + quote + "," + quote + "]");
    }
    assert(releases == 12);
    run(Invalid, EvalDynamic, u8(7));
    run(Invalid, EvalDynamic, u8(7), u8(4), 0u, building);
    run(Invalid, EvalDynamic, u8(7), u8(2), 0u, 0u, building);
    run(Invalid, EvalDynamic, u8(7), u8(4), 0u, 1u, building);
    run(Invalid, EvalDynamic, u8(7), u8(4), 0u, 0u, building + 8);
    assert(releases == 12);
    run(Invalid, EvalDynamic, u8(7), u8(4), 0u, 0u, building,
        u8(4), 0u, 1u, building);
    assert(releases == 13);
    fail_price = true;
    run(Memory, EvalDynamic, u8(3), u8(4), 0u, building);
    run(Memory, EvalDynamic, u8(7), u8(4), 0u, 0u, building);
    assert(releases == 15);
    auto remote = entry(Colony, 2, 0x1160);
    auto world = entry(Planet, 2, 0x950);
    put(remote + 0x10f8, 2u);
    put(world + 0xd0, 1u);
    put(world + 0x540, 1u);
    put(world + 0xe0, 2u);
    put(world + 0x50, 2u);
    auto defender = entry(Army, 2, 0x2d0);
    put(vec(subject, 0x2b68, 1, 4), 2u);
    put(defender + 0x16c, 1u);
    put(defender + 0x170, 2u);
    put(defender + 0x174, empty);
    put(defender + 0x2c1, u8(1));
    contains(run(0, EvalDynamic, u8(1)), "\"garrisons\":[{\"army_power\":42.75");
    put(ptr(country, 0x48) + 2, u8(2));
    contains(run(0, EvalDynamic, u8(1)), "\"garrisons\":[]");
}
