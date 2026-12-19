// linkle_mirror (Bo version): mirror Bo (daNpcWrestler_c, type 0) so his face ends up on the same side
// as Linkle's. Linkle and the Elder Goron are left completely untouched.
//
// How it works:
//   * Around Bo's Execute, his J3D model's base scale on one axis (bo_axis, default X) is forced
//     negative, so his skeleton and animations (sumo moves included) are computed mirrored.
//   * Around his draw the scale stays negative. A negative scale flips triangle winding, so front/back
//     culling is swapped on his materials. Restored when he stops being mirrored and when the mod unloads.
//
// UNVERIFIED NAMES (the compiler will tell us): daNpcWrestler_c::Execute, daNpcWrestler_c::Draw,
// daNpcWrestler_c::mpMorf (may be mpMorf[0] or something else), mDoExt_McaMorfSO::getModel, and the
// J3D getters. If the model member has another name, change bo_model() below.
//
// Build marker in the log: BO-MIRROR-5

#include "mods/service.hpp"
#include "mods/svc/config.h"
#include "mods/svc/hook.hpp"
#include "mods/svc/log.hpp"

#include "d/actor/d_a_npc_wrestler.h"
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

namespace {

ConfigVarHandle g_varMirror = 0;    // true = mirror Bo
ConfigVarHandle g_varCull = 0;      // true = swap culling while he is mirrored
ConfigVarHandle g_varAxis = 0;      // axis flipped on his model: 0 = X, 1 = Y, 2 = Z
ConfigVarHandle g_varCullNone = 0;  // true = culling OFF instead of swapped (test option)

bool g_mirror = true;
bool g_swapCull = true;
bool g_cullNone = true;
int64_t g_axis = 0;
int g_cullMode = 0;  // live test (press Y): 0 = swapped, 1 = none, 2 = untouched

// Last Bo we touched, so mod_shutdown can undo our changes.
daNpcWrestler_c* g_lastBo = nullptr;
uint32_t g_frame = 0;
uint32_t g_lastBoFrame = 0xFFFFFF00u;
bool g_announced = false;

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
        cb->setCullMode(static_cast<u8>(g_cullMode == 1 ? 0 : swap_cull(saved[i])));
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

// Flip before his execute so his skeleton and animations are computed mirrored.
HookAction on_bo_execute_pre(ModContext*, void* args, void*, void*) {
    auto* bo = mods::arg<daNpcWrestler_c*>(args, 0);
    if (!is_bo(bo)) {
        return HOOK_CONTINUE;
    }
    g_lastBo = bo;
    g_lastBoFrame = g_frame;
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
        if (g_cullMode == 2) {
            cull_off(m);
        } else {
            cull_on(m);
        }
    } else {
        flip_axis(m, false, g_axis);
        cull_off(m);
        g_announced = false;
    }
    return HOOK_CONTINUE;
}

void on_bo_draw_post(ModContext*, void*, void*, void*) {}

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
        register_bool("cull_none", true, &g_varCullNone) != MOD_OK ||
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

    mods::log::info("linkle_mirror initialized (build marker: BO-MIRROR-5)");
    return MOD_OK;
}

MOD_EXPORT ModResult mod_update(ModError*) {
    ++g_frame;
    refresh_config();

    // Live test keys: Y cycles the cull mode, Z cycles the flip axis.
    const bool boRecent = g_lastBo != nullptr && static_cast<uint32_t>(g_frame - g_lastBoFrame) <= 3;
    if (mDoCPd_c::getTrigY(PAD_1)) {
        if (boRecent) {
            cull_off(bo_model(g_lastBo));
        }
        g_cullMode = (g_cullMode + 1) % 3;
        if (g_cullMode == 0) {
            mods::log::info("cull mode: SWAPPED");
        } else if (g_cullMode == 1) {
            mods::log::info("cull mode: NONE");
        } else {
            mods::log::info("cull mode: UNTOUCHED");
        }
    }
    if (mDoCPd_c::getTrigZ(PAD_1)) {
        g_axis = (g_axis + 1) % 3;
        if (g_axis == 0) {
            mods::log::info("flip axis: X");
        } else if (g_axis == 1) {
            mods::log::info("flip axis: Y");
        } else {
            mods::log::info("flip axis: Z");
        }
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
