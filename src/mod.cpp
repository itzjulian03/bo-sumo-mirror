// linkle_mirror (Bo version): mirror Bo (daNpcWrestler_c, type 0) so his face ends up on the same side
// as Linkle's. Linkle and the Elder Goron are left completely untouched.
//
// How it works:
//   * Around Bo's Execute, his J3D model's base scale on one axis (bo_axis, default X) is forced
//     negative, so his skeleton and animations (sumo moves included) are computed mirrored.
//   * Around his draw the scale stays negative. A negative scale flips triangle winding, so front/back
//     culling is swapped on his materials. Restored when he stops being mirrored and when the mod unloads.
//
// Culling: swapped on his materials, and the materials' display lists are rebuilt (that rebuild is what
// makes the swap actually take effect). Flip axis is X.
//
// PLAY_AS_BO (below) lets you play Bo instead of Linkle; Linkle is then AI-controlled.
//
// Rules for the match (Bo only grabs and side-steps):
//   * Bo's slap (2) is turned into a grab (3) and his stand-still (4) into a side step (1). The game's
//     own RNG still picks everything else.
//   * The ring border is left alone (PLAY_OUT_OF_BOUNDS = false).
//   * Linkle's B button is set by LINK_B_MODE: 0 = a normal slap that Bo counters with a grab, 1 = B is a
//     grab for her, 2 = B makes Bo slap instead, 3 = her slap goes through and Bo dodges or slaps back. Bo reacts right away if he is waiting, or as soon as his
//     current side step ends.
//   * After any slap Bo makes, he waits BO_STILL_AFTER_SLAP frames (so her reaction animation can play),
//     then picks his next move: wait a bit more, side step, slap again, or grab.
//
// Build marker in the log: BO-MIRROR-35

#include "mods/service.hpp"
#include "mods/svc/config.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.hpp"

#include "d/actor/d_a_npc_wrestler.h"
#include "d/actor/d_a_alink.h"
#include "d/d_camera.h"
#include "d/d_com_inf_game.h"
#include "m_Do/m_Do_controller_pad.h"

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

DEFINE_MOD();
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(HookService, svc_hook);
IMPORT_SERVICE(ConfigService, svc_config);

DEFINE_HOOK(&daNpcWrestler_c::Execute, WrestlerExecute);
DEFINE_HOOK(&daNpcWrestler_c::Draw, WrestlerDraw);
// sumouWait is declared `inline` in the header, so it can't be named in C++ from a mod; hook by symbol.
DEFINE_HOOK_SYMBOL("daNpcWrestler_c::sumouWait", bool(daNpcWrestler_c*, void*), WrestlerSumouWait);
DEFINE_HOOK(&daAlink_c::setStickData, LinkSetStickData);
// The game's camera update; we adjust the finished camera view right after it runs.
DEFINE_HOOK_SYMBOL("fopCam_Execute", int(camera_class*), CamExecute);

namespace {

ConfigVarHandle g_varMirror = 0;    // true = mirror Bo
ConfigVarHandle g_varCull = 0;      // true = swap culling while he is mirrored
ConfigVarHandle g_varAxis = 0;      // axis flipped on his model: 0 = X, 1 = Y, 2 = Z
ConfigVarHandle g_varCullNone = 0;  // true = culling OFF instead of swapped (test option)

// true  = YOU play Bo with the pad (A grab, B slap, Y/Z stand still, stick or D-pad left/right = side step)
//         and Linkle is AI-controlled.
// false = normal game: you play Linkle and Bo is AI-controlled.
constexpr bool PLAY_AS_BO = false;

bool g_mirror = true;
bool g_swapCull = true;
bool g_cullNone = false;
int64_t g_axis = 0;

// Last Bo we touched, so mod_shutdown can undo our changes.
daNpcWrestler_c* g_lastBo = nullptr;
uint32_t g_frame = 0;
uint32_t g_lastBoFrame = 0xFFFFFF00u;
bool g_announced = false;

// Linkle, captured in the setStickData hook (she only counts while she is in a sumo proc).
bool g_extentSaved = false;  // true while the real arena size is stored in g_origExtent
float g_origExtent = 0.0f;
daAlink_c* g_link = nullptr;
uint32_t g_linkFrame = 0xFFFFFF00u;

// Original cull mode of every material, per model data (the data can be shared by several actors).
std::unordered_map<J3DModelData*, std::vector<uint8_t>> g_saved;

// Type 0 is Bo, type 1 is the Elder Goron.
bool is_bo(daNpcWrestler_c* w) {
    return w != nullptr && w->getWrestlerType() == 0;
}

// ---- change this one function if the wrestler's model member has a different name ----
// mAnm_p is protected in daNpcF_c; a derived class may read it through its own type.
struct BoAccess : daNpcWrestler_c {
    static J3DModel* model_of(daNpcWrestler_c* w) {
        auto* a = static_cast<BoAccess*>(w);
        if (a->mAnm_p == nullptr) {
            return nullptr;
        }
        return a->mAnm_p->getModel();
    }
};

J3DModel* bo_model(daNpcWrestler_c* w) {
    if (w == nullptr) {
        return nullptr;
    }
    return BoAccess::model_of(w);
}
// --------------------------------------------------------------------------------------

void refresh_config() {
    bool b = false;
    if (svc_config->get_bool(mod_ctx, g_varMirror, &b) == MOD_OK) {
        g_mirror = b;
    }
    if (svc_config->get_bool(mod_ctx, g_varCull, &b) == MOD_OK) {
        g_swapCull = b;
    }
    if (svc_config->get_bool(mod_ctx, g_varCullNone, &b) == MOD_OK) {
        g_cullNone = b;
    }
}

void load_axis_from_config() {
    int64_t i = 0;
    if (svc_config->get_int(mod_ctx, g_varAxis, &i) == MOD_OK) {
        g_axis = i;
    }
}

// Make every component of the base scale positive, then (when mirrored) negate one axis.
void flip_axis(J3DModel* m, bool mirrored, int64_t axis) {
    if (m == nullptr) {
        return;
    }
    Vec* s = m->getBaseScale();
    s->x = std::fabs(s->x);
    s->y = std::fabs(s->y);
    s->z = std::fabs(s->z);
    if (!mirrored) {
        return;
    }
    if (axis == 0) {
        s->x = -s->x;
    } else if (axis == 1) {
        s->y = -s->y;
    } else if (axis == 2) {
        s->z = -s->z;
    }
}

// GX cull modes: 0 = none, 1 = front, 2 = back. Swap front and back, leave none alone.
uint8_t swap_cull(uint8_t c) {
    if (c == 1) {
        return 2;
    }
    if (c == 2) {
        return 1;
    }
    return c;
}

// Cull mode is baked into each material's display list when the model loads, so after changing it the
// list has to be rebuilt. Which rebuild function exists is not known, so try whichever compiles.
// Returns 0 = none available, 1 = makeSharedDisplayList, 2 = makeDisplayList.
template <class M>
int rebake_material(M* m) {
    if constexpr (requires { m->makeSharedDisplayList(); }) {
        m->makeSharedDisplayList();
        return 1;
    } else if constexpr (requires { m->makeDisplayList(); }) {
        m->makeDisplayList();
        return 2;
    } else {
        return 0;
    }
}

void log_rebake(int r) {
    if (r == 1) {
        mods::log::info("cull: rebuilt display lists (makeSharedDisplayList)");
    } else if (r == 2) {
        mods::log::info("cull: rebuilt display lists (makeDisplayList)");
    } else {
        mods::log::info("cull: NO display list rebuild function found");
    }
}

void cull_on(J3DModel* m) {
    if (m == nullptr) {
        return;
    }
    J3DModelData* d = m->getModelData();
    if (g_saved.find(d) != g_saved.end()) {
        return;  // already swapped
    }
    const u16 n = d->getMaterialNum();
    std::vector<uint8_t> saved(n, 0);
    for (u16 i = 0; i < n; ++i) {
        J3DColorBlock* cb = d->getMaterialNodePointer(i)->getColorBlock();
        saved[i] = cb->getCullMode();
        cb->setCullMode(static_cast<u8>(g_cullNone ? 0 : swap_cull(saved[i])));
    }
    int r = 0;
    for (u16 i = 0; i < n; ++i) {
        r = rebake_material(d->getMaterialNodePointer(i));
    }
    log_rebake(r);
    g_saved[d] = saved;
}

void cull_off(J3DModel* m) {
    if (m == nullptr) {
        return;
    }
    J3DModelData* d = m->getModelData();
    auto it = g_saved.find(d);
    if (it == g_saved.end()) {
        return;
    }
    const u16 nowCount = d->getMaterialNum();
    for (u16 i = 0; i < it->second.size() && i < nowCount; ++i) {
        d->getMaterialNodePointer(i)->getColorBlock()->setCullMode(it->second[i]);
    }
    for (u16 i = 0; i < it->second.size() && i < nowCount; ++i) {
        rebake_material(d->getMaterialNodePointer(i));
    }
    g_saved.erase(it);
}

// ---------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------
// Push balance: Bo pushes harder, Linkle pushes weaker.
// While they are close together, how far Bo moved this frame toward (or away from) Linkle is rescaled,
// and Linkle is shifted by the same extra amount so they stay locked together.
//   along > 0  : Bo is pushing her      -> multiplied by BO_PUSH_SCALE
//   along < 0  : she is pushing him     -> multiplied by LINK_PUSH_SCALE
// Set both to 1.0 to turn this off.
// ---------------------------------------------------------------------------------------------

constexpr float BO_PUSH_SCALE = 1.1f;
constexpr float LINK_PUSH_SCALE = 0.4f;
constexpr float OUTSIDE_BOOST = 1.6f;  // extra multiplier for both sides while outside the real ring

bool g_prevValid = false;
float g_prevBoX = 0.0f;
float g_prevBoZ = 0.0f;

void apply_push_scale(daNpcWrestler_c* bo) {
    daAlink_c* link = g_link;
    if (link == nullptr || static_cast<uint32_t>(g_frame - g_linkFrame) > 3 ||
        link->mProcID < daAlink_c::PROC_SUMOU_READY || link->mProcID > daAlink_c::PROC_SUMOU_SHIKO)
    {
        g_prevValid = false;
        return;
    }

    const float bx = bo->current.pos.x;
    const float bz = bo->current.pos.z;
    const float dx = link->current.pos.x - bx;
    const float dz = link->current.pos.z - bz;
    const float dist = std::sqrt(dx * dx + dz * dz);
    const float nearDist = bo->field_0xbdc != nullptr ? bo->field_0xbdc->grapple_distance * 1.5f : 300.0f;

    if (g_prevValid && dist > 1.0f && dist <= nearDist) {
        const float ux = dx / dist;
        const float uz = dz / dist;
        const float along = (bx - g_prevBoX) * ux + (bz - g_prevBoZ) * uz;
        // Outside the real ring the floor slows them down (steps, rough ground): boost both sides there.
        bool outside = false;
        if (g_extentSaved) {
            const float cx = bo->current.pos.x - bo->mArenaPos.x;
            const float cz = bo->current.pos.z - bo->mArenaPos.z;
            outside = std::sqrt(cx * cx + cz * cz) > g_origExtent;
        }
        if (std::fabs(along) > 0.5f) {
            float k = along > 0.0f ? BO_PUSH_SCALE : LINK_PUSH_SCALE;
            if (outside) {
                k *= OUTSIDE_BOOST;
            }
            const float extra = (k - 1.0f) * along;
            bo->current.pos.x += ux * extra;
            bo->current.pos.z += uz * extra;
            link->current.pos.x += ux * extra;
            link->current.pos.z += uz * extra;
        }
    }

    g_prevBoX = bo->current.pos.x;
    g_prevBoZ = bo->current.pos.z;
    g_prevValid = true;
}

// ---------------------------------------------------------------------------------------------
// Out of bounds: the ring-out checks compare positions against the arena size (mArenaExtent). While
// Linkle is in a sumo proc during a Bo match, make that size huge so nobody is ever "out of the ring".
// The real value is put back as soon as she leaves the sumo procs. Set to false to turn this off.
// ---------------------------------------------------------------------------------------------

constexpr bool PLAY_OUT_OF_BOUNDS = false;  // ring border left alone (this also turns off the leash and outside boost)
constexpr float HUGE_ARENA_EXTENT = 100000.0f;

void apply_out_of_bounds(daNpcWrestler_c* bo) {
    if (!PLAY_OUT_OF_BOUNDS) {
        return;
    }
    const daAlink_c* link = g_link;
    const bool inSumo = link != nullptr && static_cast<uint32_t>(g_frame - g_linkFrame) <= 3 &&
                        link->mProcID >= daAlink_c::PROC_SUMOU_READY &&
                        link->mProcID <= daAlink_c::PROC_SUMOU_SHIKO;
    if (inSumo) {
        if (!g_extentSaved) {
            g_origExtent = bo->mArenaExtent;
            g_extentSaved = true;
        }
        bo->mArenaExtent = HUGE_ARENA_EXTENT;
    } else if (g_extentSaved) {
        bo->mArenaExtent = g_origExtent;
        g_extentSaved = false;
    }
}

// ---------------------------------------------------------------------------------------------
// Soft leash: far outside the ring the sumo stops working properly (they slow down and she can't break
// free), probably because they leave the arena's event area. If the pair's midpoint gets farther from the
// arena center than LEASH_FACTOR times the real ring size, both are eased back toward the center together.
// ---------------------------------------------------------------------------------------------

constexpr float LEASH_FACTOR = 1.8f;  // times the real ring size
constexpr float LEASH_PULL = 0.25f;   // fraction of the overshoot corrected per frame

void apply_leash(daNpcWrestler_c* bo) {
    daAlink_c* link = g_link;
    if (!PLAY_OUT_OF_BOUNDS || !g_extentSaved || link == nullptr ||
        static_cast<uint32_t>(g_frame - g_linkFrame) > 3 || link->mProcID < daAlink_c::PROC_SUMOU_READY ||
        link->mProcID > daAlink_c::PROC_SUMOU_SHIKO)
    {
        return;
    }
    const float mx = (bo->current.pos.x + link->current.pos.x) * 0.5f - bo->mArenaPos.x;
    const float mz = (bo->current.pos.z + link->current.pos.z) * 0.5f - bo->mArenaPos.z;
    const float d = std::sqrt(mx * mx + mz * mz);
    const float limit = g_origExtent * LEASH_FACTOR;
    if (d <= limit || d < 1.0f) {
        return;
    }
    const float pull = (d - limit) * LEASH_PULL;
    const float sx = -mx / d * pull;
    const float sz = -mz / d * pull;
    bo->current.pos.x += sx;
    bo->current.pos.z += sz;
    link->current.pos.x += sx;
    link->current.pos.z += sz;
}

// Flip before his execute so his skeleton and animations are computed mirrored.
HookAction on_bo_execute_pre(ModContext*, void* args, void*, void*) {
    auto* bo = mods::arg<daNpcWrestler_c*>(args, 0);
    if (!is_bo(bo)) {
        return HOOK_CONTINUE;
    }
    g_lastBo = bo;
    g_lastBoFrame = g_frame;
    apply_out_of_bounds(bo);
    if (g_mirror) {
        flip_axis(bo_model(bo), true, g_axis);
    }
    return HOOK_CONTINUE;
}

// Keep the flip through the draw; if the mod is switched off, put him back.
void on_bo_execute_post(ModContext*, void* args, void*, void*) {
    auto* bo = mods::arg<daNpcWrestler_c*>(args, 0);
    if (!is_bo(bo)) {
        return;
    }
    J3DModel* m = bo_model(bo);
    flip_axis(m, g_mirror, g_axis);
    if (!g_mirror) {
        cull_off(m);
    }
    apply_push_scale(bo);
    apply_leash(bo);
}

// The cull swap stays on while he is mirrored (J3D draws are queued, so restoring right after the draw
// call could undo it before the GPU work runs).
HookAction on_bo_draw_pre(ModContext*, void* args, void*, void*) {
    auto* bo = mods::arg<daNpcWrestler_c*>(args, 0);
    if (!is_bo(bo)) {
        return HOOK_CONTINUE;
    }
    J3DModel* m = bo_model(bo);
    g_lastBo = bo;
    g_lastBoFrame = g_frame;
    if (g_mirror) {
        if (!g_announced) {
            g_announced = true;
            mods::log::info("linkle_mirror: Bo is MIRRORED (draw hook running)");
        }
        flip_axis(m, true, g_axis);
        if (g_swapCull) {
            cull_on(m);
        } else {
            cull_off(m);
        }
    } else {
        flip_axis(m, false, g_axis);
        cull_off(m);
        g_announced = false;
    }
    return HOOK_CONTINUE;
}

void on_bo_draw_post(ModContext*, void*, void*, void*) {}

// ---------------------------------------------------------------------------------------------
// Sumo rules: Bo only grabs and side-steps; Linkle can't slap
// ---------------------------------------------------------------------------------------------

enum BoAction : int {
    BO_WALK = 1,  // side step
    BO_SLAP = 2,
    BO_GRAB = 3,  // tackle / grab
    BO_STAND = 4,
};


// What Linkle's B button (her slap) does:
//   0 = a normal slap, and Bo counters it with a grab
//   1 = B becomes a GRAB for her (she can't slap)
//   2 = B makes BO slap instead (she doesn't slap)
//   3 = her slap goes through, and Bo REACTS to it:
//         - if he is standing still, he sidesteps (dodges it)
//         - if he is sidestepping, her slap is cancelled and he slaps as soon as he is free (to stun her)
//       In this mode Bo also stands still sometimes (his stand-still is no longer turned into a sidestep).
constexpr int LINK_B_MODE = 3;

// Bo dodges almost every grab Linkle tries while she is standing still (LINK_B_MODE 3 only). Each such
// grab press has this percent chance of being allowed to land; otherwise Bo side steps away. If she grabs
// while she is side stepping, Bo always counters with a grab (original game behavior). Set to 100 to turn
// the standing dodge off.
constexpr uint32_t LINK_GRAB_LAND_PERCENT = 10;

uint32_t g_forceGrabUntil = 0;  // frame until which Bo is forced to grab
uint32_t g_forceSlapUntil = 0;  // frame until which Bo is forced to slap
uint32_t g_forceWalkUntil = 0;  // frame until which Bo is forced to side step
uint32_t g_forceStillUntil = 0; // frame until which Bo is forced to stand still (after a slap)
bool g_boSlapped = false;       // Bo has slapped and has not been back in his wait state yet
// How long he waits after a slap so her reaction (punch_shock -> stagger) can play. 45 frames = 1.5 s
// if the mod's frame counter runs at 30 per second; use 90 if it runs at 60 and the wait feels too short.
constexpr uint32_t BO_STILL_AFTER_SLAP = 45;
uint32_t g_boWaitFrame = 0xFFFFFF00u;  // last frame Bo was in his wait state

// After the post-slap wait ends, Bo picks his next move: wait a bit more, side step, slap again, or grab.
bool g_afterSlapPick = false;
constexpr uint32_t BO_PICK_WAIT_MORE = 30;
constexpr uint32_t BO_PICK_WALK = 45;
constexpr uint32_t BO_PICK_SLAP = 60;
constexpr uint32_t BO_PICK_GRAB = 60;

bool in_bo_match() {
    return static_cast<uint32_t>(g_frame - g_lastBoFrame) <= 3;
}

// ---- playing as Bo: the real pad picks Bo's next action ----
// A / B / Y / Z are buffered for a few frames (so a press made while he is busy still counts), and the
// side step lasts only while the stick or D-pad is held. With nothing pressed Bo stands still.
constexpr uint32_t BO_INPUT_BUFFER = 12;  // frames a button press stays valid

int g_boPressAction = BO_STAND;
uint32_t g_boPressUntil = 0;
uint32_t g_boWalkUntil = 0;

void poll_bo_pad() {
    const f32 stickX = mDoCPd_c::getStickX(PAD_1);
    if (mDoCPd_c::getTrigA(PAD_1)) {
        g_boPressAction = BO_GRAB;
        g_boPressUntil = g_frame + BO_INPUT_BUFFER;
    } else if (mDoCPd_c::getTrigB(PAD_1)) {
        g_boPressAction = BO_SLAP;
        g_boPressUntil = g_frame + BO_INPUT_BUFFER;
    } else if (mDoCPd_c::getTrigY(PAD_1) || mDoCPd_c::getTrigZ(PAD_1)) {
        g_boPressAction = BO_STAND;
        g_boPressUntil = g_frame + BO_INPUT_BUFFER;
    }
    if (mDoCPd_c::getHoldLeft(PAD_1) || mDoCPd_c::getHoldRight(PAD_1) || stickX > 0.5f || stickX < -0.5f) {
        g_boWalkUntil = g_frame + 3;
    }
}

int bo_pad_action() {
    if (g_frame < g_boPressUntil) {
        return g_boPressAction;
    }
    if (g_frame < g_boWalkUntil) {
        return BO_WALK;
    }
    return BO_STAND;
}

// ---- playing as Bo: Linkle is driven by a simple AI (no slaps) ----
enum LinkIntent : int {
    INTENT_IDLE,
    INTENT_GRAB,  // mash A: grabs, and mashes through the grapple struggle
    INTENT_STRAFE_L,
    INTENT_STRAFE_R,
};

struct LinkAi {
    int intent = INTENT_IDLE;
    int framesLeft = 0;
    uint32_t rng = 0x1234567u;

    uint32_t next() {  // xorshift32; kept separate from the game's RNG
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    }
};
LinkAi g_ai;

void pick_intent() {
    const uint32_t r = g_ai.next() % 100;
    if (r < 15) {
        g_ai.intent = INTENT_IDLE;
    } else if (r < 60) {
        g_ai.intent = INTENT_GRAB;
    } else if (r < 80) {
        g_ai.intent = INTENT_STRAFE_L;
    } else {
        g_ai.intent = INTENT_STRAFE_R;
    }
    g_ai.framesLeft = 40 + static_cast<int>(g_ai.next() % 60);  // 40..99 frames
}

void run_link_ai(daAlink_c* link) {
    if (--g_ai.framesLeft <= 0) {
        pick_intent();
    }

    // Throw away what the real pad just wrote (the pad drives Bo now).
    link->mItemTrigger = 0;
    link->mItemButton = 0;
    link->mStickValue = 0.0f;
    link->mMoveValue = 0.0f;
    link->mStickAngle = 0;

    switch (g_ai.intent) {
        case INTENT_GRAB:
            if (g_frame % 6 == 0) {
                link->mItemTrigger |= (daAlink_c::daAlink_ITEM_BTN)daAlink_c::BTN_A;
            }
            break;
        case INTENT_STRAFE_L:
            link->mStickValue = link->mMoveValue = 1.0f;
            link->mStickAngle = (s16)0x4000;
            break;
        case INTENT_STRAFE_R:
            link->mStickValue = link->mMoveValue = 1.0f;
            link->mStickAngle = (s16)-0x4000;
            break;
        default:
            break;
    }

    link->mMoveAngle =
        link->mStickAngle + dCam_getControledAngleY(dComIfGp_getCamera(link->field_0x317c));
}

int constrain_bo_action(int a) {
    if (PLAY_AS_BO) {
        return bo_pad_action();
    }
    // The post-slap wait is over: pick what Bo does next (wait more / side step / slap again / grab).
    if (g_afterSlapPick && g_frame >= g_forceStillUntil) {
        g_afterSlapPick = false;
        switch (g_ai.next() % 4) {
            case 0:
                g_forceStillUntil = g_frame + BO_PICK_WAIT_MORE;
                mods::log::info("linkle_mirror: after-slap pick = WAIT MORE");
                break;
            case 1:
                g_forceWalkUntil = g_frame + BO_PICK_WALK;
                mods::log::info("linkle_mirror: after-slap pick = SIDE STEP");
                break;
            case 2:
                g_forceSlapUntil = g_frame + BO_PICK_SLAP;
                mods::log::info("linkle_mirror: after-slap pick = SLAP AGAIN");
                break;
            default:
                g_forceGrabUntil = g_frame + BO_PICK_GRAB;
                mods::log::info("linkle_mirror: after-slap pick = GRAB");
                break;
        }
    }
    if (g_frame < g_forceStillUntil) {
        return BO_STAND;
    }
    if (g_frame < g_forceSlapUntil) {
        if (!g_boSlapped) {
            mods::log::info("linkle_mirror: Bo SLAP chosen");
        }
        g_boSlapped = true;
        return BO_SLAP;
    }
    if (g_frame < g_forceWalkUntil) {
        return BO_WALK;
    }
    if (g_frame < g_forceGrabUntil) {
        return BO_GRAB;
    }
    if (a == BO_SLAP) {
        return BO_GRAB;
    }
    if (a == BO_STAND && LINK_B_MODE != 3) {
        return BO_WALK;
    }
    return a;
}

// Runs only while Bo is in his wait state. The original rolls sumouAI() on the first frame of the state;
// the pre-hook fixes later frames (when the action is carried out) and the post-hook fixes the new roll.
HookAction on_sumou_wait_pre(ModContext*, void* args, void*, void*) {
    auto* w = mods::arg<daNpcWrestler_c*>(args, 0);
    if (is_bo(w)) {
        // Back in his wait state after a slap: stand still so Linkle can play her reaction.
        const bool entering = static_cast<uint32_t>(g_frame - g_boWaitFrame) > 2;
        g_boWaitFrame = g_frame;
        if (entering) {
            if (g_boSlapped) {
                mods::log::info("linkle_mirror: Bo back in wait state AFTER a slap");
            } else {
                mods::log::info("linkle_mirror: Bo entered wait state");
            }
        }
        if (entering && g_boSlapped) {
            g_boSlapped = false;
            g_forceStillUntil = g_frame + BO_STILL_AFTER_SLAP;
            g_forceSlapUntil = 0;
            g_afterSlapPick = true;
        }
        w->mWrestlerAction = constrain_bo_action(w->mWrestlerAction);
    }
    return HOOK_CONTINUE;
}

void on_sumou_wait_post(ModContext*, void* args, void*, void*) {
    auto* w = mods::arg<daNpcWrestler_c*>(args, 0);
    if (is_bo(w)) {
        w->mWrestlerAction = constrain_bo_action(w->mWrestlerAction);
    }
}

// Linkle's slap: let it through, and make Bo counter it with a grab.
void on_set_stick_data_post(ModContext*, void* args, void*, void*) {
    auto* link = mods::arg<daAlink_c*>(args, 0);
    g_link = link;
    g_linkFrame = g_frame;
    if (!in_bo_match()) {
        return;
    }
    if (PLAY_AS_BO) {
        if (link->mProcID >= daAlink_c::PROC_SUMOU_READY && link->mProcID <= daAlink_c::PROC_SUMOU_SHIKO) {
            run_link_ai(link);
        }
        return;
    }
    if (link->mProcID < daAlink_c::PROC_SUMOU_READY || link->mProcID > daAlink_c::PROC_SUMOU_SHIKO) {
        return;
    }
    if (link->mItemTrigger & daAlink_c::BTN_B) {
        if (LINK_B_MODE == 0) {
            g_forceGrabUntil = g_frame + 120;  // her slap goes through; Bo counters with a grab
        } else if (LINK_B_MODE == 3) {
            // her slap goes through; Bo reacts to what he is doing right now
            const bool boWaiting = static_cast<uint32_t>(g_frame - g_boWaitFrame) <= 2;
            const int boAction = g_lastBo != nullptr ? g_lastBo->mWrestlerAction : 0;
            if (boWaiting && boAction == BO_STAND) {
                g_forceWalkUntil = g_frame + 45;  // standing still: dodge by side stepping
                mods::log::info("linkle_mirror: Linkle slapped, Bo standing -> he DODGES");
            } else if (!boWaiting && boAction == BO_WALK) {
                // mid side step: her slap is cancelled, and Bo slaps as soon as he is free
                link->mItemTrigger = static_cast<decltype(link->mItemTrigger)>(
                    link->mItemTrigger & ~static_cast<int>(daAlink_c::BTN_B));
                link->mItemButton = static_cast<decltype(link->mItemButton)>(
                    link->mItemButton & ~static_cast<int>(daAlink_c::BTN_B));
                g_forceSlapUntil = g_frame + 90;
                mods::log::info("linkle_mirror: Linkle slapped, Bo side stepping -> slap cancelled, Bo will SLAP");
            } else {
                mods::log::info("linkle_mirror: Linkle slapped, Bo neither waiting-still nor side stepping");
            }
        } else {
            // her B never reaches the game as a slap
            link->mItemTrigger = static_cast<decltype(link->mItemTrigger)>(
                link->mItemTrigger & ~static_cast<int>(daAlink_c::BTN_B));
            if (LINK_B_MODE == 1) {
                link->mItemTrigger |= (daAlink_c::daAlink_ITEM_BTN)daAlink_c::BTN_A;  // ...it is a grab
            } else {
                g_forceSlapUntil = g_frame + 60;  // ...Bo slaps instead
            }
        }
    }
    if (LINK_B_MODE == 3 && (link->mItemTrigger & daAlink_c::BTN_A)) {
        const bool boWaiting = static_cast<uint32_t>(g_frame - g_boWaitFrame) <= 2;
        const int boAction = g_lastBo != nullptr ? g_lastBo->mWrestlerAction : 0;
        // Not while Bo is grabbing or slapping (A is also how she mashes out of his grab).
        if (boAction != BO_GRAB && boAction != BO_SLAP) {
            if (link->checkSumouLeftMove() || link->checkSumouRightMove()) {
                // She tries to grab while side stepping: like the original game, Bo counters with a grab.
                g_forceGrabUntil = g_frame + 90;
                mods::log::info("linkle_mirror: Linkle grab while side stepping -> Bo COUNTERS with a grab");
            } else if ((g_ai.next() % 100) >= LINK_GRAB_LAND_PERCENT) {
                if (boWaiting && boAction == BO_STAND) {
                    g_forceWalkUntil = g_frame + 45;  // standing still: dodge by side stepping away
                    mods::log::info("linkle_mirror: Linkle grab, Bo standing -> he DODGES");
                }
            } else {
                mods::log::info("linkle_mirror: Linkle grab allowed to land");
            }
        }
    }
    if (LINK_B_MODE != 0 && LINK_B_MODE != 3 && (link->mItemButton & daAlink_c::BTN_B)) {
        link->mItemButton = static_cast<decltype(link->mItemButton)>(
            link->mItemButton & ~static_cast<int>(daAlink_c::BTN_B));
    }
}

// ---------------------------------------------------------------------------------------------
// Follow camera: during the sumo match the camera keeps a fixed place RELATIVE to the two fighters
// (their midpoint, turned by the direction from Bo to Linkle). So it stays on their side while they
// sidestep, grab, and turn around the ring. The right stick changes that place instead of the world
// position: stick left/right orbits around them, up/down zooms.
// ---------------------------------------------------------------------------------------------

constexpr bool FOLLOW_CAMERA = false;
constexpr float CAM_START_ANGLE = 1.5707963f;  // 90 degrees = straight out to their side
constexpr float CAM_START_DIST = 520.0f;
constexpr float CAM_HEIGHT = 170.0f;     // camera height above the fighters
constexpr float CAM_LOOK_HEIGHT = 100.0f;  // aim point height above the fighters' midpoint
constexpr float CAM_ORBIT_SPEED = 0.04f;   // radians per frame at full stick
constexpr float CAM_ZOOM_SPEED = 8.0f;

struct FollowCam {
    bool active = false;
    float theta = CAM_START_ANGLE;  // angle around the pair, relative to the Bo-to-Linkle direction
    float dist = CAM_START_DIST;
    float dirX = 0.0f;              // smoothed Bo-to-Linkle direction
    float dirZ = 1.0f;
    float eyeX = 0.0f;
    float eyeY = 0.0f;
    float eyeZ = 0.0f;
};
FollowCam g_cam;
bool g_camLogged = false;

// The right-stick function names are not known for sure, so only use them if they exist.
template <class P>
float sub_stick_x() {
    if constexpr (requires { P::getSubStickX(PAD_1); }) {
        return P::getSubStickX(PAD_1);
    } else {
        return 0.0f;
    }
}

template <class P>
float sub_stick_y() {
    if constexpr (requires { P::getSubStickY(PAD_1); }) {
        return P::getSubStickY(PAD_1);
    } else {
        return 0.0f;
    }
}

template <class C>
bool set_camera_view(C* c, float ex, float ey, float ez, float cx, float cy, float cz) {
    if constexpr (requires { c->lookat.eye.x; c->lookat.center.x; }) {
        c->lookat.eye.x = ex;
        c->lookat.eye.y = ey;
        c->lookat.eye.z = ez;
        c->lookat.center.x = cx;
        c->lookat.center.y = cy;
        c->lookat.center.z = cz;
        return true;
    } else {
        return false;
    }
}

void on_cam_post(ModContext*, void* args, void*, void*) {
    if (!FOLLOW_CAMERA) {
        return;
    }
    auto* cam = mods::arg<camera_class*>(args, 0);
    daAlink_c* link = g_link;
    daNpcWrestler_c* bo = g_lastBo;
    const bool live = cam != nullptr && link != nullptr && bo != nullptr &&
                      static_cast<uint32_t>(g_frame - g_linkFrame) <= 3 &&
                      static_cast<uint32_t>(g_frame - g_lastBoFrame) <= 3 &&
                      link->mProcID >= daAlink_c::PROC_SUMOU_READY &&
                      link->mProcID <= daAlink_c::PROC_SUMOU_SHIKO;
    if (!live) {
        g_cam.active = false;
        return;
    }

    const float bx = bo->current.pos.x;
    const float bz = bo->current.pos.z;
    const float lx = link->current.pos.x;
    const float lz = link->current.pos.z;
    const float dx = lx - bx;
    const float dz = lz - bz;
    const float d = std::sqrt(dx * dx + dz * dz);

    const bool first = !g_cam.active;
    if (first) {
        g_cam.active = true;
        g_cam.theta = CAM_START_ANGLE;
        g_cam.dist = CAM_START_DIST;
        if (d > 1.0f) {
            g_cam.dirX = dx / d;
            g_cam.dirZ = dz / d;
        }
    } else if (d > 1.0f) {
        // smooth the pair's direction so a quick turn doesn't whip the camera around
        g_cam.dirX += (dx / d - g_cam.dirX) * 0.15f;
        g_cam.dirZ += (dz / d - g_cam.dirZ) * 0.15f;
        const float n = std::sqrt(g_cam.dirX * g_cam.dirX + g_cam.dirZ * g_cam.dirZ);
        if (n > 0.001f) {
            g_cam.dirX /= n;
            g_cam.dirZ /= n;
        }
    }

    // right stick: left/right orbits around them, up/down zooms (changes the placement, not the world position)
    g_cam.theta += sub_stick_x<mDoCPd_c>() * CAM_ORBIT_SPEED;
    g_cam.dist -= sub_stick_y<mDoCPd_c>() * CAM_ZOOM_SPEED;
    if (g_cam.dist < 250.0f) {
        g_cam.dist = 250.0f;
    } else if (g_cam.dist > 1500.0f) {
        g_cam.dist = 1500.0f;
    }

    const float cx = (bx + lx) * 0.5f;
    const float cz = (bz + lz) * 0.5f;
    const float cy = (bo->current.pos.y + link->current.pos.y) * 0.5f;

    const float ang = std::atan2(g_cam.dirX, g_cam.dirZ) + g_cam.theta;
    const float tx = cx + std::sin(ang) * g_cam.dist;
    const float tz = cz + std::cos(ang) * g_cam.dist;
    const float ty = cy + CAM_HEIGHT;

    if (first) {
        g_cam.eyeX = tx;
        g_cam.eyeY = ty;
        g_cam.eyeZ = tz;
    } else {
        g_cam.eyeX += (tx - g_cam.eyeX) * 0.25f;
        g_cam.eyeY += (ty - g_cam.eyeY) * 0.25f;
        g_cam.eyeZ += (tz - g_cam.eyeZ) * 0.25f;
    }

    const bool ok = set_camera_view(cam, g_cam.eyeX, g_cam.eyeY, g_cam.eyeZ, cx, cy + CAM_LOOK_HEIGHT, cz);
    if (!g_camLogged) {
        g_camLogged = true;
        if (ok) {
            mods::log::info("linkle_mirror: follow camera is running");
        } else {
            mods::log::info("linkle_mirror: follow camera could not find the camera view fields");
        }
    }
}

ModResult register_int(const char* name, int64_t def, ConfigVarHandle* out) {
    ConfigVarDesc d = CONFIG_VAR_DESC_INIT;
    d.name = name;
    d.type = CONFIG_VAR_INT;
    d.default_int = def;
    return svc_config->register_var(mod_ctx, &d, out);
}

ModResult register_bool(const char* name, bool def, ConfigVarHandle* out) {
    ConfigVarDesc d = CONFIG_VAR_DESC_INIT;
    d.name = name;
    d.type = CONFIG_VAR_BOOL;
    d.default_bool = def;
    return svc_config->register_var(mod_ctx, &d, out);
}

}  // namespace

extern "C" {

MOD_EXPORT ModResult mod_initialize(ModError* error) {
    if (register_bool("mirror_bo", true, &g_varMirror) != MOD_OK ||
        register_bool("swap_cull", true, &g_varCull) != MOD_OK ||
        register_bool("cull_none", false, &g_varCullNone) != MOD_OK ||
        register_int("bo_axis", 0, &g_varAxis) != MOD_OK)
    {
        return mods::set_error(error, MOD_ERROR, "failed to register config vars");
    }
    refresh_config();
    load_axis_from_config();

    if (mods::hook::add_pre<WrestlerExecute>(on_bo_execute_pre) != MOD_OK ||
        mods::hook::add_post<WrestlerExecute>(on_bo_execute_post) != MOD_OK)
    {
        return mods::set_error(error, MOD_ERROR, "failed to hook daNpcWrestler_c::Execute");
    }
    if (mods::hook::add_pre<WrestlerDraw>(on_bo_draw_pre) != MOD_OK ||
        mods::hook::add_post<WrestlerDraw>(on_bo_draw_post) != MOD_OK)
    {
        return mods::set_error(error, MOD_ERROR, "failed to hook daNpcWrestler_c::Draw");
    }

    if (mods::hook::add_pre<WrestlerSumouWait>(on_sumou_wait_pre) != MOD_OK ||
        mods::hook::add_post<WrestlerSumouWait>(on_sumou_wait_post) != MOD_OK)
    {
        mods::log::info("linkle_mirror: could not hook sumouWait, Bo keeps his normal moves");
    }
    if (mods::hook::add_post<CamExecute>(on_cam_post) != MOD_OK) {
        mods::log::info("linkle_mirror: could not hook the camera update, camera is unchanged");
    }
    if (mods::hook::add_post<LinkSetStickData>(on_set_stick_data_post) != MOD_OK) {
        mods::log::info("linkle_mirror: could not hook setStickData, Linkle's slap is not blocked");
    }

    mods::log::info("linkle_mirror initialized (build marker: BO-MIRROR-35)");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) {
    ++g_frame;
    refresh_config();
    if (PLAY_AS_BO) {
        poll_bo_pad();
    }

    return MOD_OK;
}

MOD_EXPORT ModResult mod_shutdown(ModError*) {
    // Mods can be disabled/reloaded at runtime: undo what we changed so nothing stays flipped.
    if (g_lastBo != nullptr && static_cast<uint32_t>(g_frame - g_lastBoFrame) <= 3) {
        J3DModel* m = bo_model(g_lastBo);
        cull_off(m);
        flip_axis(m, false, g_axis);
    }
    mods::log::info("linkle_mirror unloaded");
    return MOD_OK;
}
}
