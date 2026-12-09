// "Unlock All Levels" option (General settings, off by default): makes every mission selectable in the
// game's level select. The hook is in recomp/swrs.toml.

#include "recomp.h"
#include "zelda_config.h"

// Level select setup (ovl1 0x800BCB20): $a2 is the highest selectable mission index. The game takes it from
// the progress byte 0x801216FF (capped at 15) and raises it to 0x10/0x11/0x12 when the bonus missions'
// unlock flags (state 0x80121710 +0x0C / +0x18) are set; the menu then gets the mask (1 << ($a2 + 1)) - 1.
// Called before 0x800BCBF8, where $a2 is final and the default selection is clamped to it. The setting is
// read each time the level select opens.
extern "C" void swrs_level_select_range(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    if (zelda64::get_all_levels_mode() == zelda64::AllLevelsMode::On) {
        ctx->r6 = 0x12;  // all 16 missions plus the three bonus missions
    }
}
