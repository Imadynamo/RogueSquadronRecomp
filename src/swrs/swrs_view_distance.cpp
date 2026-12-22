// "View Distance" option (General settings, Original by default): lets missions draw further before the fog.
// The hooks are in recomp/swrs.toml.
//
// How the game does it (see the Rogue Squadron notes, "Fog and draw distance"):
// - Each level has one view distance, the far value at +0x28 of the view block (0x801298F0 in missions, in units
//   of 256). The projection (func_80011394), the fog (start = far x the level's fog fraction, end = far, set
//   every frame by the terrain update func_8003BAB4) and the object visibility test (func_8001780C) all read it.
//   The radar reads it too, so the stored value is left alone and each of those readers is scaled instead.
// - The terrain has its own reach (func_8003AB80: [0x80091F7C] x scale / f(fov)) and a fixed number of cells,
//   set when a level's terrain is created (func_8003C758(n), n = 2048). A longer reach selects more cells than
//   that, and then no terrain is drawn at all, so n is raised with the square of the factor (capped at 8191, the
//   2x amount). The cell selection works in grids of cells: the game's are 64 x 64, which the original reach
//   nearly fills (boxes up to 55 cells), so recomp/swrs.toml moves them to 128 x 128 ones at 0x80F00000 (measured
//   boxes up to 91 cells at 2x). swrs_view_clamp_window below stays as a safety net.
// - The bigger terrain buffers don't fit in the game's heap. func_8003C758 makes them first (func_8003F220, then
//   the cell list at 0x8003C7D4) and then loads the rest of the level; while it makes them, allocations
//   (func_800020C0) come from a block at 0x80900000-0x80EFFFFF instead, and the game's free (func_8000227C) ignores
//   pointers into it. The terrain microcode command reads cell data through RSP addresses, which have 24 bits, so
//   the block has to be below 16 MB: the runtime's heap (from 0x81000000) wraps around to the bottom of RAM there.
//   0x80801000-0x80FFFFFF is the runtime's area for compiled game patches, which this project doesn't have.
//
// The factor is picked up when a mission's terrain is created and kept until the next one, so a change in the
// menu applies from the next mission on. Only missions (overlay 0) are affected; cutscenes and menus stay as they
// are.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "recomp.h"
#include "librecomp/addresses.hpp"
#include "zelda_config.h"

namespace {
    constexpr int32_t OverlayIndexAddress = (int32_t)0x8002E520; // 0 = missions, 1 = front end, 2 = cutscenes
    constexpr uint32_t MaxTerrainCells = 8191;                   // 2048 x 2^2, kept inside 13 bits
    constexpr uint32_t ArenaStart = 0x80900000;
    constexpr uint32_t ArenaSize = 0x80F00000 - ArenaStart; // the bigger cell-selection grids follow (swrs.toml)

    float view_scale = 1.0f;          // in use for the current mission's terrain
    constexpr int32_t OriginalPoolSlots = 192; // object pool (see "Bigger object pool" below)
    constexpr int32_t OriginalHandles = 2048;
    int32_t pool_slots = OriginalPoolSlots;    // as set up most recently; func_800371A8 (free all) uses it
    int32_t handle_count = OriginalHandles;
    bool redirect_allocations = false; // while func_8003C758 runs with a scale above 1
    uint8_t* arena = nullptr;          // host pointer to the block
    uint32_t arena_start = 0;          // its N64 address
    uint32_t arena_used = 0;
    int32_t view_max_window = 0;      // widest terrain box (cells) since the last terrain setup, for the log

    float scale_for_mode(zelda64::ViewDistanceMode mode) {
        switch (mode) {
            case zelda64::ViewDistanceMode::Far:
                return 1.5f;
            case zelda64::ViewDistanceMode::VeryFar:
                return 2.0f;
            default:
                return 1.0f;
        }
    }

    float configured_scale() {
        // Test override: SWRS_VIEW_SCALE=<factor> (clamped to 1..2).
        static const char* env = std::getenv("SWRS_VIEW_SCALE");
        if (env != nullptr) {
            return std::clamp((float)std::atof(env), 1.0f, 2.0f);
        }
        return scale_for_mode(zelda64::get_view_distance_mode());
    }

    bool in_mission(uint8_t* rdram) {
        return MEM_W(0, OverlayIndexAddress) == 0;
    }

    // Diagnostic (SWRS_VIEW_SCALE_STORED=1): scale the stored far value itself instead of its readers, to find
    // readers that aren't hooked (the radar scales with it too).
    bool scale_stored_far() {
        static const bool enabled = std::getenv("SWRS_VIEW_SCALE_STORED") != nullptr;
        return enabled;
    }

    float current_scale(uint8_t* rdram) {
        return (in_mission(rdram) && !scale_stored_far()) ? view_scale : 1.0f;
    }
}

// func_8003C758 entry: $a0 = number of terrain cells. Picks up the factor for this terrain and, above 1, raises
// the cell count by its square and starts serving the setup's allocations from the arena.
extern "C" void swrs_view_terrain_setup_begin(uint8_t* rdram, recomp_context* ctx) {
    view_max_window = 0;
    view_scale = in_mission(rdram) ? configured_scale() : 1.0f;
    redirect_allocations = false;
    if (view_scale <= 1.0f) {
        return;
    }

    if (arena == nullptr) {
        arena_start = ArenaStart;
        arena = rdram + (ArenaStart - 0x80000000U);
    }

    arena_used = 0;
    redirect_allocations = true;
    const uint32_t cells = (uint32_t)ctx->r4;
    const uint32_t wanted = (uint32_t)(cells * view_scale * view_scale + 0.5f);
    const uint32_t raised = std::min(wanted, MaxTerrainCells);
    ctx->r4 = raised;
    fprintf(stderr, "[view] scale %.2f: terrain cells %u -> %u\n", view_scale, cells, raised);
}

// func_8003C758 after the cell buffers (before 0x8003C7DC).
extern "C" void swrs_view_terrain_setup_end(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    (void)ctx;
    if (redirect_allocations) {
        fprintf(stderr, "[view] terrain buffers: %u KB from the arena\n", arena_used / 1024);
    }
    redirect_allocations = false;
}

// func_800020C0 entry (the game's allocator, $a0 = size, $a1 = flags). Returns 1 when it handled the call. (int,
// not bool: the generated C calls hooks without a declaration, so it expects an int.)
extern "C" int swrs_view_alloc(uint8_t* rdram, recomp_context* ctx) {
    if (!redirect_allocations) {
        return 0;
    }

    const uint32_t size = ((uint32_t)ctx->r4 + 15U) & ~15U;
    if (size == 0 || arena_used + size > ArenaSize) {
        if (size != 0) {
            fprintf(stderr, "[view] arena full, %u bytes go to the game's heap\n", size);
        }
        return 0;
    }

    static const bool log_allocs = std::getenv("SWRS_VIEW_LOG") != nullptr;
    if (log_allocs) {
        fprintf(stderr, "[view] alloc %u bytes flags %X -> %08X\n", (uint32_t)ctx->r4, (uint32_t)ctx->r5, arena_start + arena_used);
    }
    std::memset(arena + arena_used, 0, size);
    ctx->r2 = (int32_t)(arena_start + arena_used);
    arena_used += size;
    return 1;
}

// func_8000227C entry (the game's free, $a0 = pointer). Returns 1 for pointers into the arena, which the game's
// heap never handed out.
extern "C" int swrs_view_free(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    if (arena == nullptr) {
        return 0;
    }

    const uint32_t ptr = (uint32_t)ctx->r4;
    return ((ptr >= arena_start) && (ptr < arena_start + ArenaSize)) ? 1 : 0;
}

// Readers of the view's far value, each hooked right after it is loaded into a float register.
extern "C" void swrs_view_scale_f0(uint8_t* rdram, recomp_context* ctx) {
    ctx->f0.fl *= current_scale(rdram);
}

extern "C" void swrs_view_scale_f2(uint8_t* rdram, recomp_context* ctx) {
    ctx->f2.fl *= current_scale(rdram);
}

extern "C" void swrs_view_scale_f4(uint8_t* rdram, recomp_context* ctx) {
    ctx->f4.fl *= current_scale(rdram);
}

// func_80039C3C (terrain window for the cell selection), before 0x80039E08: the view pyramid's five points (the
// camera first, then the four far corners) have been turned into a box of cells, x0 = [0x80123980], width $v1,
// y0 = [0x80123988], height $v0, and copied to sp+0x10 relative to (x0, y0) (12 bytes each: x, height, z). The
// selection then draws the pyramid's edges into fixed grids (the game's were 64 x 64 at 0x80121980, 0x80122980
// and 0x80123990; swrs.toml moves them to 128 x 128 ones at 0x80F00400, 0x80F04400 and 0x80F10000), so a box or a
// point past the grid would write over the data after them. 2x stays well inside 128 cells, so this is a safety
// net: an axis wider than the grid gets a window that holds the camera and as much of the box as fits, and each far
// corner is pulled in along its line from the camera until it lies inside: the view keeps its angles and only
// loses reach where the window ends.
extern "C" void swrs_view_clamp_window(uint8_t* rdram, recomp_context* ctx) {
    constexpr int32_t GridSize = 128; // must match the grids in swrs.toml
    constexpr float Margin = 1.0f;
    constexpr float Limit = (float)GridSize - 0.01f;

    int32_t sizes[2] = { (int32_t)ctx->r3, (int32_t)ctx->r2 };
    const int32_t widest = std::max(sizes[0], sizes[1]);
    if (widest > view_max_window) {
        view_max_window = widest;
        fprintf(stderr, "[view] widest terrain box so far: %d cells\n", widest);
    }
    if ((sizes[0] <= GridSize) && (sizes[1] <= GridSize)) {
        return;
    }

    static int logs = 0;
    if (logs < 5) {
        logs++;
        fprintf(stderr, "[view] terrain window %d x %d kept to %d x %d\n", sizes[0], sizes[1], GridSize, GridSize);
    }

    auto read_float = [&](int32_t offset) {
        const uint32_t bits = (uint32_t)MEM_W(offset, ctx->r29);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    auto write_float = [&](int32_t offset, float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        MEM_W(offset, ctx->r29) = (int32_t)bits;
    };

    // Points as (x, z), relative to the box.
    float points[5][2];
    for (int i = 0; i < 5; i++) {
        points[i][0] = read_float(0x10 + i * 12 + 0);
        points[i][1] = read_float(0x10 + i * 12 + 8);
    }

    const int32_t origin_addresses[2] = { (int32_t)0x80123980, (int32_t)0x80123988 };
    for (int axis = 0; axis < 2; axis++) {
        const int32_t size = sizes[axis];
        if (size <= GridSize) {
            continue;
        }

        // The box's middle, moved as little as needed to keep the camera inside the window.
        const float camera = points[0][axis];
        const int32_t lowest = (int32_t)std::ceil(camera + Margin - (float)GridSize);
        const int32_t highest = (int32_t)std::floor(camera - Margin);
        const int32_t shift = std::clamp(std::clamp((size - GridSize) / 2, lowest, highest), 0, size - GridSize);
        MEM_W(0, origin_addresses[axis]) = MEM_W(0, origin_addresses[axis]) + shift;
        for (auto& point : points) {
            point[axis] -= (float)shift;
        }
        sizes[axis] = GridSize;
    }

    const float camera_x = std::clamp(points[0][0], 0.0f, Limit);
    const float camera_z = std::clamp(points[0][1], 0.0f, Limit);
    points[0][0] = camera_x;
    points[0][1] = camera_z;
    for (int i = 1; i < 5; i++) {
        const float dx = points[i][0] - camera_x;
        const float dz = points[i][1] - camera_z;
        float t = 1.0f;
        auto fit = [&](float camera, float delta) {
            if (camera + delta * t > Limit) {
                t = (Limit - camera) / delta;
            }
            else if (camera + delta * t < 0.0f) {
                t = -camera / delta;
            }
        };
        fit(camera_x, dx);
        fit(camera_z, dz);
        points[i][0] = std::clamp(camera_x + dx * t, 0.0f, Limit);
        points[i][1] = std::clamp(camera_z + dz * t, 0.0f, Limit);
    }

    for (int i = 0; i < 5; i++) {
        write_float(0x10 + i * 12 + 0, points[i][0]);
        write_float(0x10 + i * 12 + 8, points[i][1]);
    }
    ctx->r3 = sizes[0];
    ctx->r2 = sizes[1];
}

// Debug aid (SWRS_VIEW_LOG=1): the terrain object and its handle at +0x104 before func_8003BAB4 passes it on.
extern "C" void swrs_view_debug_terrain(uint8_t* rdram, recomp_context* ctx) {
    if (scale_stored_far() && in_mission(rdram)) {
        constexpr int32_t FarAddress = (int32_t)0x80129918; // view block 0x801298F0 + 0x28
        static float written = 0.0f;
        uint32_t bits = (uint32_t)MEM_W(0, FarAddress);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        if (value != written) {
            written = value * view_scale;
            std::memcpy(&bits, &written, sizeof(bits));
            MEM_W(0, FarAddress) = (int32_t)bits;
            fprintf(stderr, "[view] stored far %.2f -> %.2f\n", value, written);
        }
    }
    static const bool enabled = std::getenv("SWRS_VIEW_LOG") != nullptr;
    if (!enabled) {
        return;
    }
    static uint32_t last_obj = 0;
    static uint32_t last_handle = 0xFFFFFFFF;
    const uint32_t obj = (uint32_t)ctx->r18;
    const uint32_t handle = (uint16_t)MEM_HU(0x104, ctx->r18);
    if (obj != last_obj || handle != last_handle) {
        fprintf(stderr, "[view] terrain object %08X handle %04X (arena %08X-%08X)\n", obj, handle, arena_start, arena_start + arena_used);
        last_obj = obj;
        last_handle = handle;
    }
}

// Debug aid (SWRS_VIEW_OBJLOG=1): which callers of the object visibility test (func_8001780C) see objects how far
// away, and how far the passing ones are. swrs_view_obj_site runs before each call (tags the caller),
// swrs_view_obj_result at the test's exit ($v0 = visible, sp+0x18 = view-space depth, $s2 = the view). Prints a
// table every 5 s: depths as a fraction of the original far value.
namespace {
    struct ObjSiteStats {
        uint32_t site = 0;
        uint32_t calls = 0;
        uint32_t passes = 0;
        uint32_t beyond_original = 0; // passes deeper than the unscaled far value
        float max_tested = 0.0f;
        float max_passed = 0.0f;
    };
    ObjSiteStats obj_stats[128];
    uint32_t obj_current_site = 0;
    uint32_t obj_owner = 0; // caller of the shared model draws func_8004F4F0 / func_8004F8CC
}

extern "C" void swrs_view_obj_owner(uint8_t* rdram, recomp_context* ctx, uint32_t site) {
    (void)rdram;
    (void)ctx;
    obj_owner = site;
}

extern "C" void swrs_view_obj_site(uint8_t* rdram, recomp_context* ctx, uint32_t site) {
    (void)rdram;
    (void)ctx;
    obj_current_site = site;
}

extern "C" void swrs_view_obj_result(uint8_t* rdram, recomp_context* ctx) {
    static const bool enabled = std::getenv("SWRS_VIEW_OBJLOG") != nullptr;
    if (!enabled || !in_mission(rdram)) {
        return;
    }
    auto read_float = [&](int32_t offset, gpr base) {
        const uint32_t bits = (uint32_t)MEM_W(offset, base);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    const float far_original = read_float(0x28, ctx->r18);
    const float depth = read_float(0x18, ctx->r29);
    const float fraction = far_original > 0.0f ? depth / far_original : 0.0f;
    const bool passed = ((uint32_t)ctx->r2 & 0xFF) != 0;

    // Tests from the shared model draws are filed under the object code that called them.
    const bool shared = obj_current_site >= 0x8004F4F0 && obj_current_site < 0x8004FBC4;
    const uint32_t key = shared ? obj_owner : obj_current_site;
    ObjSiteStats* stats = nullptr;
    for (auto& entry : obj_stats) {
        if (entry.site == key || entry.site == 0) {
            entry.site = key;
            stats = &entry;
            break;
        }
    }
    if (stats == nullptr) {
        return;
    }
    stats->calls++;
    stats->max_tested = std::max(stats->max_tested, fraction);
    if (passed) {
        stats->passes++;
        stats->max_passed = std::max(stats->max_passed, fraction);
        if (fraction > 1.0f) {
            stats->beyond_original++;
        }
    }

    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(5)) {
        last = now;
        fprintf(stderr, "[objvis] far %.0f, scale %.2f\n", far_original, view_scale);
        for (auto& entry : obj_stats) {
            if (entry.site == 0) {
                break;
            }
            fprintf(stderr, "[objvis] site %08X calls %6u pass %6u beyond1x %6u max tested %.2f max passed %.2f\n", entry.site,
                entry.calls, entry.passes, entry.beyond_original, entry.max_tested, entry.max_passed);
        }
    }
}

// Per-frame cell data list (found from a crash at 2x in level 4, 2026-12-21). At level load func_8003CB60 counts the
// map cells of one kind (terrain type flag 0x10) and allocates two buffers of that many 25-byte slots ([0x80127D18]
// and [0x80127D1C], one per frame parity). Each frame func_8003D3C0 gives every such cell it processes the next
// slot ([0x80127D38] counts them) with no bounds check: a cell can't be processed twice at the original reach, but a
// longer one carries the cell box past the map's edge, where the selection repeats the edge cells, and the extra
// slot ran over the next heap block's header (the game's free then crashed). The count is recorded here and a frame
// that runs out reuses the last slot.
namespace {
    int32_t cell_slot_capacity = -1;
}

// func_8003CB60 before 0x8003CD5C: $a1 = number of slots about to be allocated.
extern "C" void swrs_view_cell_slots_capacity(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    cell_slot_capacity = (int32_t)ctx->r5;
}

// func_8003D3C0 before 0x8003D474, the path that takes a slot.
extern "C" void swrs_view_cell_slot_take(uint8_t* rdram, recomp_context* ctx) {
    (void)ctx;
    constexpr int32_t CountAddress = (int32_t)0x80127D38;
    if (cell_slot_capacity <= 0) {
        return;
    }
    const int32_t used = MEM_W(0, CountAddress);
    if (used >= cell_slot_capacity) {
        static int logs = 0;
        if (logs < 5) {
            logs++;
            fprintf(stderr, "[view] cell slots: %d wanted, %d exist; reusing the last one\n", used + 1, cell_slot_capacity);
        }
        MEM_W(0, CountAddress) = cell_slot_capacity - 1;
    }
}

// Debug aid (SWRS_VIEW_OBJLOG=1, continued): depth at which each object position first reaches the visibility test
// (or comes back after 2 s without one), as a histogram per caller in tenths of the unscaled far value. Objects that
// only start existing (or being drawn) inside a fixed range show up in the same bucket at every view distance.
#include <unordered_map>
namespace {
    uint32_t obj_position = 0; // $a2 at the visibility test's entry
    struct FirstSeen {
        uint32_t site = 0;
        uint32_t buckets[26] = {}; // 0.0-0.1 ... 2.4-2.5, last = beyond
    };
    FirstSeen first_seen[128];
    std::unordered_map<uint32_t, uint32_t> last_seen_frame; // position pointer -> render counter
}

extern "C" void swrs_view_obj_entry(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    obj_position = (uint32_t)ctx->r6;
}

extern "C" void swrs_view_obj_first_seen(uint8_t* rdram, recomp_context* ctx) {
    static const bool enabled = std::getenv("SWRS_VIEW_OBJLOG") != nullptr;
    if (!enabled || !in_mission(rdram)) {
        return;
    }
    constexpr int32_t RenderCounter = (int32_t)0x8010C48C; // +4 per frame in missions
    const uint32_t frame = (uint32_t)MEM_W(0, RenderCounter);
    auto read_float = [&](int32_t offset, gpr base) {
        const uint32_t bits = (uint32_t)MEM_W(offset, base);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    const float far_original = read_float(0x28, ctx->r18);
    const float depth = read_float(0x18, ctx->r29);
    if (far_original <= 0.0f || depth <= 0.0f) {
        return;
    }

    auto it = last_seen_frame.find(obj_position);
    const bool fresh = (it == last_seen_frame.end()) || (frame - it->second > 240) || (frame < it->second);
    last_seen_frame[obj_position] = frame;
    if (!fresh) {
        return;
    }
    const bool shared = obj_current_site >= 0x8004F4F0 && obj_current_site < 0x8004FBC4;
    const uint32_t key = shared ? obj_owner : obj_current_site;
    FirstSeen* entry = nullptr;
    for (auto& candidate : first_seen) {
        if (candidate.site == key || candidate.site == 0) {
            candidate.site = key;
            entry = &candidate;
            break;
        }
    }
    if (entry == nullptr) {
        return;
    }
    const int bucket = std::min(25, (int)(depth / far_original * 10.0f));
    entry->buckets[bucket]++;

    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
        last = now;
        fprintf(stderr, "[objfirst] depth where objects first appear, per caller, tenths of the original far (scale %.2f)\n", view_scale);
        for (auto& e : first_seen) {
            if (e.site == 0) {
                break;
            }
            char line[256];
            int n = snprintf(line, sizeof(line), "[objfirst] %08X", e.site);
            for (uint32_t b : e.buckets) {
                n += snprintf(line + n, sizeof(line) - n, " %u", b);
            }
            fprintf(stderr, "%s\n", line);
        }
    }
}

// Debug aid (SWRS_VIEW_OBJLOG=1): who sends which message to the object handler func_800615E0 ($a1 = message).
extern "C" void swrs_view_obj_handler(uint8_t* rdram, recomp_context* ctx) {
    static const bool enabled = std::getenv("SWRS_VIEW_OBJLOG") != nullptr;
    if (!enabled || !in_mission(rdram)) {
        return;
    }
    struct Entry { uint32_t ra, msg, count; };
    static Entry entries[64];
    const uint32_t ra = (uint32_t)ctx->r31, msg = (uint32_t)ctx->r5 & 0xFFFF;
    for (auto& e : entries) {
        if (e.count == 0) { e.ra = ra; e.msg = msg; }
        if (e.ra == ra && e.msg == msg) { e.count++; break; }
    }
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
        last = now;
        for (auto& e : entries) {
            if (e.count == 0) break;
            fprintf(stderr, "[objmsg] ra %08X msg %u count %u\n", e.ra, e.msg, e.count);
        }
    }
}

// Object range (found 2026-12-21 from the user's report that buildings still popped in at the original distance).
// func_8003F13C is the game's "is this object near the player" test: (dx/4)^2 + (dz/4)^2 < 144, a 48-unit circle,
// about 1.35x the original far value, so objects were created (func_8003E6F8 / func_8003EB30) and kept (object
// updates through func_8003F0D0 delete an object after 21 frames out of range) just past the fog. The squared radius
// scales with the square of the view factor. SWRS_VIEW_NO_OBJECT_RANGE=1 leaves it at the original.
extern "C" void swrs_view_scale_object_range(uint8_t* rdram, recomp_context* ctx) {
    static const bool disabled = std::getenv("SWRS_VIEW_NO_OBJECT_RANGE") != nullptr;
    if (disabled) {
        return;
    }
    const float scale = current_scale(rdram);
    ctx->f0.fl *= scale * scale;
}

// Debug aid (SWRS_VIEW_OBJLOG=1): horizontal distance from the player of objects getting each message in
// func_800615E0 (object [a0+4] holds the position at +0; the player position comes from func_8003F13C's $a0).
namespace {
    uint32_t player_position = 0;
    float msg_max_distance[16] = {};
    uint32_t msg_far_count[16] = {}; // beyond 48 units
}

extern "C" void swrs_view_note_player(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    player_position = (uint32_t)ctx->r4;
}

extern "C" void swrs_view_obj_handler_distance(uint8_t* rdram, recomp_context* ctx) {
    static const bool enabled = std::getenv("SWRS_VIEW_OBJLOG") != nullptr;
    if (!enabled || !in_mission(rdram) || player_position == 0) {
        return;
    }
    auto read_float = [&](uint32_t address) {
        const uint32_t bits = (uint32_t)MEM_W(0, (int32_t)address);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    const uint32_t msg = (uint32_t)ctx->r5 & 0xF;
    const uint32_t object = (uint32_t)MEM_W(4, ctx->r4);
    if (object < 0x80000000u || object >= 0x80800000u) {
        return;
    }
    const float dx = read_float(object) - read_float(player_position);
    const float dz = read_float(object + 8) - read_float(player_position + 8);
    const float distance = std::sqrt(dx * dx + dz * dz);
    msg_max_distance[msg] = std::max(msg_max_distance[msg], distance);
    if (distance > 48.0f) {
        msg_far_count[msg]++;
    }
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
        last = now;
        for (int m = 0; m < 16; m++) {
            if (msg_max_distance[m] > 0.0f) {
                fprintf(stderr, "[objdist] msg %d max %.1f beyond48 %u\n", m, msg_max_distance[m], msg_far_count[m]);
            }
        }
    }
}

// Object spawn window: func_8003E6F8 only scans the object placement grid (4-unit cells) within +-10 cells of the
// player before the range test above ($f8 = 10.0 from 0x800318BC), so that scales with the view factor too.
extern "C" void swrs_view_scale_spawn_window(uint8_t* rdram, recomp_context* ctx) {
    static const bool disabled = std::getenv("SWRS_VIEW_NO_OBJECT_RANGE") != nullptr;
    if (disabled) {
        return;
    }
    ctx->f8.fl *= current_scale(rdram);
}

// Debug aid (always on, quiet unless it happens): the object pool is 192 slots (func_80037124; [0x80121798] = index
// of the top free slot, -1 = full). When it is full the allocator 0x800373BC deletes an existing object to make room
// (0x80037438). Logged so longer object ranges can be checked against it; SWRS_VIEW_OBJLOG=1 also prints the
// lowest free count every 10 s.
extern "C" void swrs_view_pool_evict(uint8_t* rdram, recomp_context* ctx) {
    (void)ctx;
    static int logs = 0;
    static uint32_t total = 0;
    total++;
    if (logs < 20 || (total % 100) == 0) {
        logs++;
        fprintf(stderr, "[view] object pool full: evicting an object (%u so far, mission %d)\n", total, in_mission(rdram) ? 1 : 0);
    }
}

extern "C" void swrs_view_pool_watch(uint8_t* rdram, recomp_context* ctx) {
    (void)ctx;
    static const bool enabled = std::getenv("SWRS_VIEW_OBJLOG") != nullptr;
    if (!enabled || !in_mission(rdram)) {
        return;
    }
    static int32_t lowest = 1000;
    lowest = std::min(lowest, (int32_t)MEM_W(0, (int32_t)0x80121798) + 1);
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(10)) {
        last = now;
        // Game heap: contiguous blocks with a 16-byte header (u16 flags 1 free / 2 used / 8 end, u16, u32 size).
        uint32_t block = (uint32_t)MEM_W(0, (int32_t)0x80101B08);
        uint32_t free_total = 0, free_largest = 0, used_total = 0;
        for (int guard = 0; guard < 100000 && block >= 0x80000000u && block < 0x80800000u; guard++) {
            const uint32_t word = (uint32_t)MEM_W(0, (int32_t)block);
            const uint32_t flags = word >> 16;
            const uint32_t size = (uint32_t)MEM_W(4, (int32_t)block);
            if (flags & 1) { free_total += size; free_largest = std::max(free_largest, size); }
            if (flags & 2) { used_total += size; }
            if ((flags & 8) || size > 0x800000u) break;
            block += size + 0x10;
        }
        static uint32_t lowest_free = 0xFFFFFFFFu;
        lowest_free = std::min(lowest_free, free_total);
        fprintf(stderr, "[objpool] fewest free slots so far %d of %d (now %d); heap used %u KB, free %u KB (largest %u KB, lowest %u KB)\n",
            lowest, pool_slots, (int32_t)MEM_W(0, (int32_t)0x80121798) + 1, used_total / 1024, free_total / 1024, free_largest / 1024, lowest_free / 1024);
    }
}

// Bigger object pool and handle table at Far / Very Far (2026-12-21). With the object range scaled, the 192-slot
// pool overflowed on 9 of 19 levels at 2x (level 17: 25,800 evictions in 40 s, objects deleted and made again every
// frame; at the original range levels 9, 13 and 15 already evict now and then). Both are set up by every overlay's
// init (func_80037124 pool: 0x3C-byte slots plus a stack of free-slot pointers, [0x80121798] = top index;
// func_80035930 handles: 8-byte entries in a free list, 2,048 of them), so the sizes are chosen there: the pool grows
// with the square of the configured factor (192 / 432 / 768) when a mission is being set up, the handle table in
// proportion. The original sizes are kept otherwise. Game heap in missions has ~2 MB free (heap walk, levels 4 and
// 17 at 2x); 768 slots + 8,192 handles take ~110 KB.
namespace {

    int32_t pool_slots_for_setup(uint8_t* rdram) {
        const float scale = in_mission(rdram) ? configured_scale() : 1.0f;
        const int32_t slots = (int32_t)std::lround(OriginalPoolSlots * scale * scale);
        return std::clamp(slots, OriginalPoolSlots, 1024);
    }
}

// func_80035930 before 0x80035944: $a0 = 0x4000 bytes for the handle table.
extern "C" void swrs_view_handles_size(uint8_t* rdram, recomp_context* ctx) {
    handle_count = OriginalHandles * pool_slots_for_setup(rdram) / OriginalPoolSlots;
    ctx->r4 = handle_count * 8;
    if (handle_count != OriginalHandles) {
        fprintf(stderr, "[view] object handles: %d (original %d)\n", handle_count, OriginalHandles);
    }
}

// func_80035930 before 0x80035978: the fill loop's `slti $v0, $a1, 0x800`.
extern "C" void swrs_view_handles_loop(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ctx->r2 = ((int32_t)ctx->r5 < handle_count) ? 1 : 0;
}

// func_80035930 before 0x800359B8: the last entry's next link was set to 0xFFFF at entry 2,047 (+0x3FFC).
extern "C" void swrs_view_handles_end(uint8_t* rdram, recomp_context* ctx) {
    if (handle_count == OriginalHandles) {
        return;
    }
    const gpr table = ctx->r2; // [0x80121780]
    MEM_H(0x3FFC, table) = (uint16_t)OriginalHandles; // entry 2,047 -> 2,048 again
    MEM_H((handle_count - 1) * 8 + 4, table) = 0xFFFF;
}

// func_80037124 before 0x80037130: $a0 = 0x2D00 bytes of slots.
extern "C" void swrs_view_pool_size(uint8_t* rdram, recomp_context* ctx) {
    pool_slots = pool_slots_for_setup(rdram);
    ctx->r4 = pool_slots * 0x3C;
    if (pool_slots != OriginalPoolSlots) {
        fprintf(stderr, "[view] object pool: %d slots (original %d)\n", pool_slots, OriginalPoolSlots);
    }
}

// func_80037124 before 0x80037144: $a0 = 0x300 bytes of free-slot pointers.
extern "C" void swrs_view_pool_stack_size(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ctx->r4 = pool_slots * 4;
}

// func_80037124 before 0x80037164: fill loop start ($a2 = count - 1, $a1 = last stack entry, $a0 = slots base,
// which the next instruction moves to the last slot with +0x2CC4).
extern "C" void swrs_view_pool_fill(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ctx->r6 = pool_slots - 1;
    ctx->r5 = (gpr)(int32_t)((uint32_t)ctx->r2 + (pool_slots - 1) * 4);
    ctx->r4 = (gpr)(int32_t)((uint32_t)ctx->r4 + (pool_slots - 1) * 0x3C - 0x2CC4);
}

// func_80037124 before 0x8003718C: $v0 = top index to store.
extern "C" void swrs_view_pool_top(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    ctx->r2 = pool_slots - 1;
}

// func_800371A8 before 0x800371C0 and 0x800371DC: `slti $v0, top, 0xBF` (objects remain while not all slots free).
extern "C" void swrs_view_pool_all_free_test(uint8_t* rdram, recomp_context* ctx) {
    ctx->r2 = ((int32_t)MEM_W(0, (int32_t)0x80121798) < pool_slots - 1) ? 1 : 0;
}
