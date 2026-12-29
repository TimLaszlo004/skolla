/*
 * Vampire Survivors 3D Top-Down Gameplay System (Skolla WASM ABI v2)
 *
 * Pure freestanding C11 compiled to wasm32 with zero libc / zero host FFI.
 * Drives player movement, top-down follow camera + hit shake, 4 enemy types
 * (Slime, Bat, Skeleton, Reaper Boss), 3 auto-weapons (Magic Wand, Orbital
 * Blades, Arcane Nova), XP gems & pickups, level-up upgrades, pause/options
 * menus, volume sliders, music, and SFX — identically on Unity and Godot.
 */

#include "wasm/wasm_abi.h"

#define GUEST_EXPORT(name) __attribute__((export_name(name)))

/* ---- Asset IDs (must match skolla_scene.txt) ---- */
#define ASSET_HERO     1u
#define ASSET_SLIME    2u
#define ASSET_BAT      3u
#define ASSET_SKELETON 4u
#define ASSET_BOSS     5u
#define ASSET_BOLT     6u
#define ASSET_ORB      7u
#define ASSET_NOVA     8u
#define ASSET_XP_GEM   9u
#define ASSET_HEART    10u

#define AUDIO_BGM      100u
#define AUDIO_SHOOT    101u
#define AUDIO_HIT      102u
#define AUDIO_KILL     103u
#define AUDIO_XP       104u
#define AUDIO_LEVELUP  105u
#define AUDIO_HURT     106u
#define AUDIO_CLICK    107u

#define VOICE_BGM      1u

/* ---- Entity ScriptData::kind ---- */
#define KIND_PLAYER    1u
#define KIND_ENEMY     2u
#define KIND_BOLT      3u
#define KIND_ORB       4u
#define KIND_OBSTACLE  5u
#define KIND_XP        6u
#define KIND_HEART     7u
#define KIND_NOVA      8u

/* ---- Enemy archetypes (ScriptData::u0) ---- */
#define ENEMY_SLIME    0u
#define ENEMY_BAT      1u
#define ENEMY_SKELETON 2u
#define ENEMY_BOSS     3u

/* ---- Game modes ---- */
#define MODE_PLAYING   0u
#define MODE_PAUSED    1u
#define MODE_OPTIONS   2u
#define MODE_LEVELUP   3u
#define MODE_GAMEOVER  4u

/* ---- Upgrade IDs ---- */
#define UPG_WAND       0u
#define UPG_ORBS       1u
#define UPG_NOVA       2u
#define UPG_SPEED      3u
#define UPG_MIGHT      4u
#define UPG_HEART      5u
#define UPG_MAGNET     6u
#define UPG_COUNT      7u

#define ARENA_HALF     38.5f
#define MAX_ENEMIES    160u
#define MAX_XP_GEMS    180u
#define MAX_CACHED_OBS 16u
#define MAX_CACHED_FOES 220u

#define CAM_FOV_DEG    50.0f
#define CAM_TAN_HALF   0.46630766f /* tan(CAM_FOV_DEG / 2) */
#define CAM_LOOK_Y     0.8f

#define PI_F           3.14159265358979323846f
#define TWO_PI_F       6.28318530717958647692f

/* ---- Freestanding math helpers ---- */
static float m_sqrtf(float x) { return x > 0.0f ? __builtin_sqrtf(x) : 0.0f; }
static float m_fabsf(float x) { return x < 0.0f ? -x : x; }

static float m_sinf(float x) {
    /* Range-reduce to [-pi, pi] */
    int k = (int)(x / TWO_PI_F);
    x -= (float)k * TWO_PI_F;
    if (x > PI_F) x -= TWO_PI_F;
    if (x < -PI_F) x += TWO_PI_F;
    if (x > 1.5707963f) x = PI_F - x;
    if (x < -1.5707963f) x = -PI_F - x;
    float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.0083333338f - x2 * 0.0001984127f)));
}

static float m_cosf(float x) { return m_sinf(x + 1.57079632679f); }

static float m_atanf(float z) {
    float az = m_fabsf(z);
    int inv = 0;
    if (az > 1.0f) {
        az = 1.0f / az;
        inv = 1;
    }
    float z2 = az * az;
    float r = az * (0.9998660f + z2 * (-0.3302995f + z2 * (0.1801410f + z2 * (-0.0851330f + z2 * 0.0208351f))));
    if (inv) r = 1.57079632679f - r;
    return z < 0.0f ? -r : r;
}

static float m_atan2f(float y, float x) {
    if (x > 0.0f) return m_atanf(y / x);
    if (x < 0.0f) return y >= 0.0f ? m_atanf(y / x) + PI_F : m_atanf(y / x) - PI_F;
    if (y > 0.0f) return 1.57079632679f;
    if (y < 0.0f) return -1.57079632679f;
    return 0.0f;
}

static float m_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint32_t fnv1a(const char* s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 16777619u;
    }
    return h;
}

static uint32_t m_strlen(const char* s) {
    uint32_t n = 0;
    while (s[n]) ++n;
    return n;
}

/* ---- Deterministic PRNG ---- */
static uint32_t g_rng = 0x5EED1234u;
static uint32_t rng_next(void) {
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}
static float rng_f01(void) { return (float)(rng_next() & 0xFFFFFFu) / 16777216.0f; }

/* ---- Descriptor & Host Context ---- */
static SkollaWasmFrameContext* g_ctx;
static uint32_t g_arena_cursor;

static const SkollaWasmSystemDesc g_desc = {
    .abi_version = SKOLLA_WASM_ABI_VERSION,
    .struct_size = sizeof(SkollaWasmSystemDesc),
    .read_mask = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_RENDERABLE | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .write_mask = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_RENDERABLE | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .flags = SKOLLA_WASM_FLAG_READ_INPUT | SKOLLA_WASM_FLAG_READ_UI_EVENTS | SKOLLA_WASM_FLAG_EMIT_COMMANDS,
    .script_kind = 0u,
    .priority = 0,
    .max_commands = 1024u,
    .name = "VampireSurvivors",
};

/* ---- Command & String Arena Helpers ---- */
static uint32_t arena_push(const char* s, uint32_t len) {
    if (!g_ctx->string_arena_ptr || g_arena_cursor + len > g_ctx->string_arena_capacity) {
        return 0xFFFFFFFFu;
    }
    uint8_t* dst = (uint8_t*)(g_ctx->string_arena_ptr + g_arena_cursor);
    for (uint32_t i = 0; i < len; ++i) dst[i] = (uint8_t)s[i];
    uint32_t off = g_arena_cursor;
    g_arena_cursor += len;
    return off;
}

static SkollaWasmCommand* alloc_cmd(uint32_t type) {
    if (!g_ctx->commands_ptr || g_ctx->command_count >= g_ctx->command_capacity) {
        return (SkollaWasmCommand*)0;
    }
    SkollaWasmCommand* cmds = (SkollaWasmCommand*)g_ctx->commands_ptr;
    SkollaWasmCommand* c = &cmds[g_ctx->command_count++];
    uint32_t* words = (uint32_t*)c;
    for (uint32_t i = 0; i < 16u; ++i) words[i] = 0u;
    c->type = type;
    return c;
}

static void cmd_set_time_scale(float scale) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_SET_TIME_SCALE);
    if (c) c->f[0] = scale;
}

static void cmd_host_action(uint32_t action) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_HOST_ACTION);
    if (c) c->u0 = action;
}

static void cmd_audio_play(uint32_t voice_id, uint32_t asset_id, uint32_t bus, uint32_t flags, float vol, float pitch) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_AUDIO_PLAY);
    if (!c) return;
    c->u0 = voice_id;
    c->u1 = asset_id;
    c->u2 = bus;
    c->u3 = flags;
    c->f[0] = vol;
    c->f[1] = pitch;
}

static void cmd_audio_control(uint32_t target, uint32_t action, float value) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_AUDIO_CONTROL);
    if (!c) return;
    c->u0 = target;
    c->u1 = action;
    c->f[0] = value;
}

static void cmd_audio_bus_vol(uint32_t bus, float vol, uint32_t muted) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_AUDIO_BUS_VOLUME);
    if (!c) return;
    c->u0 = bus;
    c->u1 = muted;
    c->f[0] = vol;
}

static void cmd_ui_text(const char* id, const char* text) {
    uint32_t id_len = m_strlen(id);
    uint32_t tx_len = m_strlen(text);
    uint32_t id_off = arena_push(id, id_len);
    uint32_t tx_off = arena_push(text, tx_len);
    if (id_off == 0xFFFFFFFFu || tx_off == 0xFFFFFFFFu) return;
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_UI_SET_TEXT);
    if (!c) return;
    c->u0 = id_off;
    c->u1 = id_len;
    c->u2 = tx_off;
    c->u3 = tx_len;
}

static void cmd_ui_prop(const char* id, const char* prop, const char* val) {
    uint32_t id_len = m_strlen(id);
    uint32_t p_len = m_strlen(prop);
    uint32_t v_len = m_strlen(val);
    uint32_t id_off = arena_push(id, id_len);
    uint32_t pv_off = arena_push(prop, p_len);
    uint32_t v_off = arena_push(val, v_len);
    if (id_off == 0xFFFFFFFFu || pv_off == 0xFFFFFFFFu || v_off == 0xFFFFFFFFu) return;
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_UI_SET_PROPERTY);
    if (!c) return;
    c->u0 = id_off;
    c->u1 = id_len;
    c->u2 = pv_off;
    c->u3 = (p_len & 0xFFFFu) | ((v_len & 0xFFFFu) << 16u);
}

static void cmd_ui_class(const char* id, const char* cls, uint32_t active) {
    uint32_t id_len = m_strlen(id);
    uint32_t c_len = m_strlen(cls);
    uint32_t id_off = arena_push(id, id_len);
    uint32_t c_off = arena_push(cls, c_len);
    if (id_off == 0xFFFFFFFFu || c_off == 0xFFFFFFFFu) return;
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_UI_SET_CLASS);
    if (!c) return;
    c->u0 = id_off;
    c->u1 = id_len;
    c->u2 = c_off;
    c->u3 = (c_len & 0xFFFFu) | ((active ? 1u : 0u) << 16u);
}

static void cmd_ui_value(const char* id, const char* val) {
    uint32_t id_len = m_strlen(id);
    uint32_t v_len = m_strlen(val);
    uint32_t id_off = arena_push(id, id_len);
    uint32_t v_off = arena_push(val, v_len);
    if (id_off == 0xFFFFFFFFu || v_off == 0xFFFFFFFFu) return;
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_UI_SET_VALUE);
    if (!c) return;
    c->u0 = id_off;
    c->u1 = id_len;
    c->u2 = v_off;
    c->u3 = v_len;
}

static void cmd_ui_focus(const char* id) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_UI_FOCUS);
    if (!c) return;
    if (!id || !id[0]) {
        c->u0 = 0u;
        c->u1 = 0u;
        return;
    }
    uint32_t id_len = m_strlen(id);
    uint32_t id_off = arena_push(id, id_len);
    if (id_off == 0xFFFFFFFFu) return;
    c->u0 = id_off;
    c->u1 = id_len;
}

static void cmd_destroy(uint32_t entity_id) {
    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_DESTROY_ENTITY);
    if (c) c->entity_id = entity_id;
}

static void cmd_spawn_full(uint32_t asset_id, uint32_t render_flags, uint32_t kind, uint32_t sflags,
                           float px, float py, float pz,
                           float qx, float qy, float qz, float qw,
                           float sx, float sy, float sz,
                           uint32_t u0, uint32_t u1, uint32_t tint_rgba,
                           const float f10[10]) {
    SkollaWasmCommand* sp = alloc_cmd(SKOLLA_WASM_CMD_SPAWN_ENTITY);
    if (!sp) return;
    sp->u0 = asset_id;
    sp->u1 = render_flags;
    sp->u2 = kind;
    sp->u3 = sflags;
    sp->f[0] = px; sp->f[1] = py; sp->f[2] = pz;
    sp->f[3] = qx; sp->f[4] = qy; sp->f[5] = qz; sp->f[6] = qw;
    sp->f[7] = sx; sp->f[8] = sy; sp->f[9] = sz;

    SkollaWasmCommand* sd = alloc_cmd(SKOLLA_WASM_CMD_SET_SCRIPT_DATA);
    if (!sd) return;
    sd->entity_id = 0u; /* target most recently spawned entity */
    sd->u0 = u0;
    sd->u1 = u1;
    sd->u2 = tint_rgba;
    if (f10) {
        for (int i = 0; i < 10; ++i) sd->f[i] = f10[i];
    }
}

/* ---- String Formatting (zero-libc) ---- */
static char* put_str(char* p, const char* s) {
    while (*s) *p++ = *s++;
    return p;
}

static char* put_u32(char* p, uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0u) {
        *p++ = '0';
        return p;
    }
    while (v > 0u) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) *p++ = tmp[--n];
    return p;
}

static char* put_u32_2(char* p, uint32_t v) {
    *p++ = (char)('0' + ((v / 10u) % 10u));
    *p++ = (char)('0' + (v % 10u));
    return p;
}

/* ---- Quaternion helpers (RH Y-up, forward -Z) ---- */
static void quat_yaw(float rad, float out[4]) {
    float h = rad * 0.5f;
    out[0] = 0.0f;
    out[1] = m_sinf(h);
    out[2] = 0.0f;
    out[3] = m_cosf(h);
}

static void quat_look_at(float ex, float ey, float ez, float tx, float ty, float tz, float q[4]) {
    float fx = tx - ex, fy = ty - ey, fz = tz - ez;
    float fl = m_sqrtf(fx * fx + fy * fy + fz * fz);
    if (fl < 1e-6f) { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; return; }
    fx /= fl; fy /= fl; fz /= fl;
    float zx = -fx, zy = -fy, zz = -fz;
    /* up = (0, 1, 0), x = normalize(cross(up, z)) = (zz, 0, -zx) */
    float xx = zz, xy = 0.0f, xz = -zx;
    float xl = m_sqrtf(xx * xx + xz * xz);
    if (xl < 1e-6f) { xx = 1.0f; xy = 0.0f; xz = 0.0f; }
    else { xx /= xl; xz /= xl; }
    float yx = zy * xz - zz * xy;
    float yy = zz * xx - zx * xz;
    float yz = zx * xy - zy * xx;
    float m00 = xx, m01 = yx, m02 = zx;
    float m10 = xy, m11 = yy, m12 = zy;
    float m20 = xz, m21 = yz, m22 = zz;
    float tr = m00 + m11 + m22;
    if (tr > 0.0f) {
        float s = m_sqrtf(tr + 1.0f) * 2.0f;
        q[3] = 0.25f * s;
        q[0] = (m21 - m12) / s;
        q[1] = (m02 - m20) / s;
        q[2] = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        float s = m_sqrtf(1.0f + m00 - m11 - m22) * 2.0f;
        q[3] = (m21 - m12) / s;
        q[0] = 0.25f * s;
        q[1] = (m01 + m10) / s;
        q[2] = (m02 + m20) / s;
    } else if (m11 > m22) {
        float s = m_sqrtf(1.0f + m11 - m00 - m22) * 2.0f;
        q[3] = (m02 - m20) / s;
        q[0] = (m01 + m10) / s;
        q[1] = 0.25f * s;
        q[2] = (m12 + m21) / s;
    } else {
        float s = m_sqrtf(1.0f + m22 - m00 - m11) * 2.0f;
        q[3] = (m10 - m01) / s;
        q[0] = (m02 + m20) / s;
        q[1] = (m12 + m21) / s;
        q[2] = 0.25f * s;
    }
}

/* ---- Persistent Game State ---- */
static uint32_t g_booted = 0u;
static uint32_t g_mode = MODE_PLAYING;
static uint32_t g_reset_pending = 0u;

/* Input state */
static uint32_t g_key_mask = 0u; /* bit0=W, 1=S, 2=A, 3=D */
static float    g_stick_x = 0.0f;
static float    g_stick_y = 0.0f;
static float    g_mouse_x = 0.0f, g_mouse_y = 0.0f;   /* cursor, viewport pixels */
static float    g_view_w = 1280.0f, g_view_h = 720.0f;
static uint32_t g_mouse_move = 0u; /* left button held, pressed on the world */
static float    g_wheel = 0.0f;    /* fractional wheel notches (touchpads) */

/* Player stats & progression */
static float    g_px = 0.0f, g_pz = 0.0f, g_pyaw = 0.0f;
static float    g_hp = 100.0f, g_max_hp = 100.0f;
static float    g_invuln = 0.0f;
static float    g_xp = 0.0f, g_xp_next = 10.0f;
static uint32_t g_level = 1u;
static uint32_t g_kills = 0u;
static float    g_elapsed = 0.0f;
static uint32_t g_wave = 1u;
static float    g_next_boss_time = 40.0f;

/* Weapon & passive levels */
static uint32_t g_lv_wand = 1u;
static uint32_t g_lv_orbs = 0u;
static uint32_t g_lv_nova = 0u;
static uint32_t g_lv_speed = 1u;
static uint32_t g_lv_might = 1u;
static uint32_t g_lv_magnet = 1u;

static float    g_wand_cd = 0.35f;
static float    g_nova_cd = 2.0f;
static float    g_orb_angle = 0.0f;
static float    g_spawn_cd = 0.8f;

/* Audio & Options */
static uint32_t g_vol_master = 80u;
static uint32_t g_vol_music = 65u;
static uint32_t g_vol_sfx = 85u;
static uint32_t g_muted = 0u;
static uint32_t g_zoom_idx = 1u; /* 0=Close, 1=Normal, 2=Far */
static float    g_sfx_hit_cd = 0.0f;
static float    g_sfx_xp_cd = 0.0f;
static uint32_t g_xp_pitch_streak = 0u;

/* Camera smoothing & shake */
static float    g_cam_x = 0.0f, g_cam_z = 0.0f;
static float    g_cam_shake = 0.0f;

/* Upgrade modal choices */
static uint32_t g_choices[3] = {0u, 1u, 2u};
static float    g_hud_refresh = 0.0f;

/* Cached per-frame spatial arrays (zero allocation) */
typedef struct ObsInfo { float x, z, r; } ObsInfo;
static ObsInfo g_obs[MAX_CACHED_OBS];
static uint32_t g_obs_count = 0u;

typedef struct FoeInfo { uint32_t idx; float x, z, r; } FoeInfo;
static FoeInfo g_foes[MAX_CACHED_FOES];
static uint32_t g_foe_count = 0u;

/* ---- Upgrade Metadata ---- */
static const char* upgrade_title(uint32_t u) {
    switch (u) {
        case UPG_WAND:   return "MAGIC WAND +";
        case UPG_ORBS:   return "ORBITAL BLADES +";
        case UPG_NOVA:   return "ARCANE NOVA +";
        case UPG_SPEED:  return "SWIFT BOOTS +";
        case UPG_MIGHT:  return "ARCANE MIGHT +";
        case UPG_HEART:  return "VITAL HEART +";
        case UPG_MAGNET: return "MAGNET RING +";
        default:         return "POWER UP";
    }
}

static const char* upgrade_desc(uint32_t u) {
    switch (u) {
        case UPG_WAND:   return "Faster fire rate, extra bolts & pierce";
        case UPG_ORBS:   return "Add spinning fiery blades orbiting you";
        case UPG_NOVA:   return "Periodic arcane shockwave blasts all nearby foes";
        case UPG_SPEED:  return "+12% movement speed to dodge swarms";
        case UPG_MIGHT:  return "+25% damage across all weapons";
        case UPG_HEART:  return "+25 Max HP and restore 40 HP right now";
        case UPG_MAGNET: return "+35% XP gem magnetic pickup range";
        default:         return "";
    }
}

/* ---- Audio Volume Sync ---- */
static void sync_audio_volumes(void) {
    cmd_audio_bus_vol(SKOLLA_AUDIO_BUS_MASTER, (float)g_vol_master * 0.01f, g_muted);
    cmd_audio_bus_vol(SKOLLA_AUDIO_BUS_MUSIC,  (float)g_vol_music * 0.01f,  g_muted);
    cmd_audio_bus_vol(SKOLLA_AUDIO_BUS_SFX,    (float)g_vol_sfx * 0.01f,    g_muted);
    cmd_audio_bus_vol(SKOLLA_AUDIO_BUS_UI,     (float)g_vol_sfx * 0.01f,    g_muted);
}

static void sync_options_labels(void) {
    char buf[48];
    char* p;

    p = put_str(buf, "Master Volume: "); p = put_u32(p, g_vol_master); p = put_str(p, "%"); *p = 0;
    cmd_ui_text("lbl_master", buf);
    p = put_u32(buf, g_vol_master); *p = 0;
    cmd_ui_value("slider_master", buf);

    p = put_str(buf, "Music Volume: "); p = put_u32(p, g_vol_music); p = put_str(p, "%"); *p = 0;
    cmd_ui_text("lbl_music", buf);
    p = put_u32(buf, g_vol_music); *p = 0;
    cmd_ui_value("slider_music", buf);

    p = put_str(buf, "SFX Volume: "); p = put_u32(p, g_vol_sfx); p = put_str(p, "%"); *p = 0;
    cmd_ui_text("lbl_sfx", buf);
    p = put_u32(buf, g_vol_sfx); *p = 0;
    cmd_ui_value("slider_sfx", buf);

    cmd_ui_text("btn_mute", g_muted ? "Audio: MUTED" : "Audio: ON");
    cmd_ui_text("btn_zoom",
                g_zoom_idx == 0u ? "Camera Zoom: CLOSE" :
                g_zoom_idx == 1u ? "Camera Zoom: NORMAL" : "Camera Zoom: FAR");
}

static void set_mode(uint32_t new_mode) {
    g_mode = new_mode;
    cmd_ui_class("pause_overlay",    "hidden", new_mode != MODE_PAUSED);
    cmd_ui_class("options_overlay",  "hidden", new_mode != MODE_OPTIONS);
    cmd_ui_class("levelup_overlay",  "hidden", new_mode != MODE_LEVELUP);
    cmd_ui_class("gameover_overlay", "hidden", new_mode != MODE_GAMEOVER);

    if (new_mode == MODE_PLAYING) {
        cmd_set_time_scale(1.0f);
        cmd_audio_control(VOICE_BGM, SKOLLA_AUDIO_SET_VOLUME, 1.0f);
        cmd_ui_focus("");
    } else {
        cmd_set_time_scale(0.0f);
        cmd_audio_control(VOICE_BGM, SKOLLA_AUDIO_SET_VOLUME, 0.40f);
        if (new_mode == MODE_PAUSED) {
            cmd_ui_focus("btn_resume");
        } else if (new_mode == MODE_OPTIONS) {
            sync_options_labels();
            cmd_ui_focus("slider_master");
        } else if (new_mode == MODE_LEVELUP) {
            cmd_ui_focus("btn_upg_0");
        } else if (new_mode == MODE_GAMEOVER) {
            cmd_ui_focus("btn_retry");
        }
    }
}

static void refresh_hud(uint32_t live_enemies) {
    char buf[96];
    char* p;

    uint32_t hp_i = g_hp > 0.0f ? (uint32_t)(g_hp + 0.5f) : 0u;
    uint32_t mhp_i = (uint32_t)(g_max_hp + 0.5f);
    p = put_str(buf, "HP "); p = put_u32(p, hp_i); p = put_str(p, " / "); p = put_u32(p, mhp_i); *p = 0;
    cmd_ui_text("hp_label", buf);

    uint32_t hp_pct = mhp_i > 0u ? (hp_i * 100u) / mhp_i : 0u;
    if (hp_pct > 100u) hp_pct = 100u;
    p = put_u32(buf, hp_pct); p = put_str(p, "%"); *p = 0;
    cmd_ui_prop("hp_bar_fill", "width", buf);

    uint32_t xp_i = (uint32_t)g_xp;
    uint32_t xpn_i = (uint32_t)g_xp_next;
    p = put_str(buf, "LV "); p = put_u32(p, g_level);
    p = put_str(p, "   XP "); p = put_u32(p, xp_i); p = put_str(p, " / "); p = put_u32(p, xpn_i); *p = 0;
    cmd_ui_text("lv_label", buf);

    uint32_t xp_pct = g_xp_next > 0.5f ? (uint32_t)((g_xp / g_xp_next) * 100.0f) : 0u;
    if (xp_pct > 100u) xp_pct = 100u;
    p = put_u32(buf, xp_pct); p = put_str(p, "%"); *p = 0;
    cmd_ui_prop("xp_bar_fill", "width", buf);

    uint32_t secs = (uint32_t)g_elapsed;
    p = put_u32_2(buf, secs / 60u); *p++ = ':'; p = put_u32_2(p, secs % 60u); *p = 0;
    cmd_ui_text("timer_text", buf);

    p = put_str(buf, "WAVE "); p = put_u32(p, g_wave); *p = 0;
    cmd_ui_text("wave_text", buf);

    p = put_str(buf, "KILLS "); p = put_u32(p, g_kills); *p = 0;
    cmd_ui_text("kills_text", buf);

    p = put_str(buf, "FOES "); p = put_u32(p, live_enemies); *p = 0;
    cmd_ui_text("enemies_text", buf);

    p = put_str(buf, "WAND LV"); p = put_u32(p, g_lv_wand);
    p = put_str(p, "  |  ORBS LV"); p = put_u32(p, g_lv_orbs);
    p = put_str(p, "  |  NOVA LV"); p = put_u32(p, g_lv_nova);
    p = put_str(p, "  |  MIGHT LV"); p = put_u32(p, g_lv_might);
    p = put_str(p, "  |  SPD LV"); p = put_u32(p, g_lv_speed); *p = 0;
    cmd_ui_text("weapons_text", buf);
}

static void open_level_up(void) {
    /* Pick 3 distinct upgrades */
    uint32_t pool[UPG_COUNT];
    for (uint32_t i = 0; i < UPG_COUNT; ++i) pool[i] = i;
    for (uint32_t i = UPG_COUNT - 1u; i > 0u; --i) {
        uint32_t j = rng_next() % (i + 1u);
        uint32_t tmp = pool[i];
        pool[i] = pool[j];
        pool[j] = tmp;
    }
    for (uint32_t k = 0; k < 3u; ++k) g_choices[k] = pool[k];

    char tbuf[48];
    char* p = put_str(tbuf, "LEVEL "); p = put_u32(p, g_level); p = put_str(p, "!"); *p = 0;
    cmd_ui_text("levelup_title", tbuf);

    cmd_ui_text("upg_title_0", upgrade_title(g_choices[0]));
    cmd_ui_text("upg_desc_0",  upgrade_desc(g_choices[0]));
    cmd_ui_text("upg_title_1", upgrade_title(g_choices[1]));
    cmd_ui_text("upg_desc_1",  upgrade_desc(g_choices[1]));
    cmd_ui_text("upg_title_2", upgrade_title(g_choices[2]));
    cmd_ui_text("upg_desc_2",  upgrade_desc(g_choices[2]));

    cmd_audio_play(0u, AUDIO_LEVELUP, SKOLLA_AUDIO_BUS_SFX, 0u, 0.9f, 1.0f);
    set_mode(MODE_LEVELUP);
}

static void apply_upgrade(uint32_t slot) {
    if (slot >= 3u) return;
    uint32_t u = g_choices[slot];
    if (u == UPG_WAND)        g_lv_wand++;
    else if (u == UPG_ORBS)   g_lv_orbs++;
    else if (u == UPG_NOVA)   g_lv_nova++;
    else if (u == UPG_SPEED)  g_lv_speed++;
    else if (u == UPG_MIGHT)  g_lv_might++;
    else if (u == UPG_MAGNET) g_lv_magnet++;
    else if (u == UPG_HEART) {
        g_max_hp += 25.0f;
        g_hp += 40.0f;
        if (g_hp > g_max_hp) g_hp = g_max_hp;
    }
    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.8f, 1.15f);
    set_mode(MODE_PLAYING);
    g_hud_refresh = 0.0f;
}

static void trigger_restart(void) {
    g_reset_pending = 1u;
    g_px = 0.0f; g_pz = 0.0f; g_pyaw = 0.0f;
    g_cam_x = 0.0f; g_cam_z = 0.0f; g_cam_shake = 0.0f;
    g_hp = 100.0f; g_max_hp = 100.0f; g_invuln = 0.0f;
    g_xp = 0.0f; g_xp_next = 10.0f; g_level = 1u;
    g_kills = 0u; g_elapsed = 0.0f; g_wave = 1u; g_next_boss_time = 40.0f;
    g_lv_wand = 1u; g_lv_orbs = 0u; g_lv_nova = 0u;
    g_lv_speed = 1u; g_lv_might = 1u; g_lv_magnet = 1u;
    g_wand_cd = 0.35f; g_nova_cd = 1.8f; g_spawn_cd = 0.6f;
    g_hud_refresh = 0.0f;
    cmd_audio_control(VOICE_BGM, SKOLLA_AUDIO_STOP, 0.0f);
    cmd_audio_play(VOICE_BGM, AUDIO_BGM, SKOLLA_AUDIO_BUS_MUSIC, SKOLLA_AUDIO_PLAY_LOOP, 1.0f, 1.0f);
    set_mode(MODE_PLAYING);
}

static void push_outside_obstacles(float* x, float* z, float radius) {
    /* Arena perimeter clamp */
    float lim = ARENA_HALF - radius;
    *x = m_clampf(*x, -lim, lim);
    *z = m_clampf(*z, -lim, lim);
    /* Circle-vs-circle pushout against the 8 arena pillars */
    for (uint32_t i = 0; i < g_obs_count; ++i) {
        float dx = *x - g_obs[i].x;
        float dz = *z - g_obs[i].z;
        float min_d = radius + g_obs[i].r;
        float d2 = dx * dx + dz * dz;
        if (d2 < min_d * min_d) {
            float d = m_sqrtf(d2);
            if (d < 1e-4f) { dx = 1.0f; dz = 0.0f; d = 1.0f; }
            float push = (min_d - d) / d;
            *x += dx * push;
            *z += dz * push;
        }
    }
}

static void spawn_enemy(uint32_t archetype) {
    float angle = rng_f01() * TWO_PI_F;
    float dist = 19.0f + rng_f01() * 7.0f;
    float ex = m_clampf(g_px + m_cosf(angle) * dist, -ARENA_HALF + 1.5f, ARENA_HALF - 1.5f);
    float ez = m_clampf(g_pz + m_sinf(angle) * dist, -ARENA_HALF + 1.5f, ARENA_HALF - 1.5f);
    /* Near an arena edge the clamp can land on the player: use the other side. */
    if ((ex - g_px) * (ex - g_px) + (ez - g_pz) * (ez - g_pz) < 12.0f * 12.0f) {
        ex = m_clampf(g_px - m_cosf(angle) * dist, -ARENA_HALF + 1.5f, ARENA_HALF - 1.5f);
        ez = m_clampf(g_pz - m_sinf(angle) * dist, -ARENA_HALF + 1.5f, ARENA_HALF - 1.5f);
    }
    push_outside_obstacles(&ex, &ez, 1.1f);

    float wave_scale = 1.0f + (float)(g_wave - 1u) * 0.22f;
    uint32_t asset = ASSET_SLIME;
    float hp = 22.0f * wave_scale;
    float spd = 2.65f + (float)(g_wave - 1u) * 0.12f;
    float rad = 0.62f;
    float dmg = 10.0f;
    float scale = 1.0f;

    if (archetype == ENEMY_BAT) {
        asset = ASSET_BAT;
        hp = 16.0f * wave_scale;
        spd = 4.45f + (float)(g_wave - 1u) * 0.15f;
        rad = 0.55f;
        dmg = 8.0f;
        scale = 0.95f;
    } else if (archetype == ENEMY_SKELETON) {
        asset = ASSET_SKELETON;
        hp = 54.0f * wave_scale;
        spd = 2.15f + (float)(g_wave - 1u) * 0.10f;
        rad = 0.72f;
        dmg = 16.0f;
        scale = 1.08f;
    } else if (archetype == ENEMY_BOSS) {
        asset = ASSET_BOSS;
        hp = 340.0f * wave_scale;
        spd = 2.55f;
        rad = 1.25f;
        dmg = 24.0f;
        scale = 1.15f;
    }

    float f10[10] = {hp, hp, spd, rad, dmg, 0.0f, 0.0f, 0.0f, rng_f01() * TWO_PI_F, 0.0f};
    cmd_spawn_full(asset, SKOLLA_RENDER_VISIBLE | SKOLLA_RENDER_CAST_SHADOWS,
                   KIND_ENEMY, 0u,
                   ex, 0.0f, ez, 0.0f, 0.0f, 0.0f, 1.0f,
                   scale, scale, scale,
                   archetype, 0u, 0u, f10);
}

static void spawn_xp_gem(float x, float z, float xp_val, uint32_t tier) {
    /* Packed 0xAABBGGRR: blue (common), green (medium), gold (boss/rare) */
    uint32_t tint = 0xFFFFB030u; /* bright cyan-blue */
    float sc = 0.85f;
    if (tier == 1u) {
        tint = 0xFF44FF66u; /* emerald green */
        sc = 1.05f;
    } else if (tier >= 2u) {
        tint = 0xFF33D8FFu; /* rich gold */
        sc = 1.35f;
    }
    float f10[10] = {xp_val, rng_f01() * TWO_PI_F, 0, 0, 0, 0, 0, 0, 0, 0};
    cmd_spawn_full(ASSET_XP_GEM, SKOLLA_RENDER_VISIBLE, KIND_XP, 0u,
                   x, 0.45f, z, 0.0f, 0.0f, 0.0f, 1.0f,
                   sc, sc, sc, tier, 0u, tint, f10);
}

static void handle_inputs_and_ui_events(void) {
    /* 1) Raw input events */
    if (g_ctx->input_events_ptr && g_ctx->input_event_count > 0u) {
        const SkollaInputEvent* evs = (const SkollaInputEvent*)g_ctx->input_events_ptr;
        for (uint32_t i = 0; i < g_ctx->input_event_count; ++i) {
            const SkollaInputEvent* e = &evs[i];
            if (e->device_type == SKOLLA_INPUT_KEYBOARD) {
                uint32_t bit = 0u;
                if (e->code == SKOLLA_KEY_W || e->code == SKOLLA_KEY_UP)    bit = 1u << 0u;
                if (e->code == SKOLLA_KEY_S || e->code == SKOLLA_KEY_DOWN)  bit = 1u << 1u;
                if (e->code == SKOLLA_KEY_A || e->code == SKOLLA_KEY_LEFT)  bit = 1u << 2u;
                if (e->code == SKOLLA_KEY_D || e->code == SKOLLA_KEY_RIGHT) bit = 1u << 3u;
                if (bit) {
                    if (e->action == SKOLLA_INPUT_ACTION_PRESS)        g_key_mask |= bit;
                    else if (e->action == SKOLLA_INPUT_ACTION_RELEASE) g_key_mask &= ~bit;
                }
                if (e->action == SKOLLA_INPUT_ACTION_PRESS) {
                    if (e->code == SKOLLA_KEY_ESCAPE || e->code == SKOLLA_KEY_P) {
                        if (g_mode == MODE_PLAYING) {
                            cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                            set_mode(MODE_PAUSED);
                        } else if (g_mode == MODE_PAUSED) {
                            cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                            set_mode(MODE_PLAYING);
                        } else if (g_mode == MODE_OPTIONS) {
                            cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                            set_mode(MODE_PAUSED);
                        }
                    } else if (g_mode == MODE_LEVELUP) {
                        if (e->code == SKOLLA_KEY_1) apply_upgrade(0u);
                        else if (e->code == SKOLLA_KEY_2) apply_upgrade(1u);
                        else if (e->code == SKOLLA_KEY_3) apply_upgrade(2u);
                    }
                }
            } else if (e->device_type == SKOLLA_INPUT_VIEWPORT) {
                if (e->analog_x >= 1.0f && e->analog_y >= 1.0f) {
                    g_view_w = e->analog_x;
                    g_view_h = e->analog_y;
                }
            } else if (e->device_type == SKOLLA_INPUT_MOUSE) {
                if (e->action == SKOLLA_INPUT_ACTION_MOVE && e->code == SKOLLA_MOUSE_MOTION_ABSOLUTE) {
                    g_mouse_x = e->analog_x;
                    g_mouse_y = e->analog_y;
                } else if (e->action == SKOLLA_INPUT_ACTION_PRESS && e->code == SKOLLA_MOUSE_PRIMARY) {
                    g_mouse_move = g_mode == MODE_PLAYING &&
                                   (e->ui_flags & SKOLLA_INPUT_UI_POINTER) == 0u;
                } else if (e->action == SKOLLA_INPUT_ACTION_RELEASE && e->code == SKOLLA_MOUSE_PRIMARY) {
                    g_mouse_move = 0u;
                } else if (e->action == SKOLLA_INPUT_ACTION_SCROLL && g_mode == MODE_PLAYING &&
                           (e->ui_flags & (SKOLLA_INPUT_UI_POINTER | SKOLLA_INPUT_UI_HANDLED)) == 0u) {
                    /* +y scrolls down: zoom out. */
                    g_wheel += m_clampf(e->analog_y, -3.0f, 3.0f);
                    while (g_wheel >= 1.0f) {
                        if (g_zoom_idx < 2u) g_zoom_idx++;
                        g_wheel -= 1.0f;
                    }
                    while (g_wheel <= -1.0f) {
                        if (g_zoom_idx > 0u) g_zoom_idx--;
                        g_wheel += 1.0f;
                    }
                }
            } else if (e->device_type == SKOLLA_INPUT_GAMEPAD) {
                if (e->action == SKOLLA_INPUT_ACTION_MOVE && e->code == SKOLLA_GP_AXIS_LEFT_STICK) {
                    if ((e->ui_flags & SKOLLA_INPUT_UI_HANDLED) == 0u) {
                        g_stick_x = e->analog_x;
                        g_stick_y = e->analog_y;
                    }
                } else if (e->action == SKOLLA_INPUT_ACTION_PRESS) {
                    if (e->code == SKOLLA_GP_START) {
                        if (g_mode == MODE_PLAYING) set_mode(MODE_PAUSED);
                        else if (g_mode == MODE_PAUSED || g_mode == MODE_OPTIONS) set_mode(MODE_PLAYING);
                    } else if (e->code == SKOLLA_GP_EAST && (e->ui_flags & SKOLLA_INPUT_UI_HANDLED) == 0u) {
                        if (g_mode == MODE_OPTIONS) set_mode(MODE_PAUSED);
                        else if (g_mode == MODE_PAUSED) set_mode(MODE_PLAYING);
                    }
                }
            }
        }
    }

    /* 2) RmlUi DOM events (clicks & slider changes) */
    if (g_ctx->ui_events_ptr && g_ctx->ui_event_count > 0u) {
        const SkollaWasmUiEvent* uevs = (const SkollaWasmUiEvent*)g_ctx->ui_events_ptr;
        const uint32_t H_RESUME  = fnv1a("btn_resume");
        const uint32_t H_OPTIONS = fnv1a("btn_options");
        const uint32_t H_RESTART = fnv1a("btn_restart");
        const uint32_t H_QUIT    = fnv1a("btn_quit");
        const uint32_t H_GO_QUIT = fnv1a("btn_go_quit");
        const uint32_t H_RETRY   = fnv1a("btn_retry");
        const uint32_t H_BACK    = fnv1a("btn_opt_back");
        const uint32_t H_MUTE    = fnv1a("btn_mute");
        const uint32_t H_ZOOM    = fnv1a("btn_zoom");
        const uint32_t H_MASTER  = fnv1a("slider_master");
        const uint32_t H_MUSIC   = fnv1a("slider_music");
        const uint32_t H_SFX     = fnv1a("slider_sfx");
        const uint32_t H_UPG0    = fnv1a("btn_upg_0");
        const uint32_t H_UPG1    = fnv1a("btn_upg_1");
        const uint32_t H_UPG2    = fnv1a("btn_upg_2");

        for (uint32_t i = 0; i < g_ctx->ui_event_count; ++i) {
            const SkollaWasmUiEvent* ev = &uevs[i];
            if (ev->event_type == SKOLLA_WASM_UI_EVENT_CLICK) {
                if (ev->element_id_hash == H_RESUME && g_mode == MODE_PAUSED) {
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                    set_mode(MODE_PLAYING);
                } else if (ev->element_id_hash == H_OPTIONS && g_mode == MODE_PAUSED) {
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                    set_mode(MODE_OPTIONS);
                } else if (ev->element_id_hash == H_BACK && g_mode == MODE_OPTIONS) {
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                    set_mode(MODE_PAUSED);
                } else if (ev->element_id_hash == H_MUTE && g_mode == MODE_OPTIONS) {
                    g_muted = g_muted ? 0u : 1u;
                    sync_audio_volumes();
                    sync_options_labels();
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                } else if (ev->element_id_hash == H_ZOOM && g_mode == MODE_OPTIONS) {
                    g_zoom_idx = (g_zoom_idx + 1u) % 3u;
                    sync_options_labels();
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                } else if ((ev->element_id_hash == H_RESTART || ev->element_id_hash == H_RETRY) &&
                           (g_mode == MODE_PAUSED || g_mode == MODE_GAMEOVER)) {
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.8f, 1.0f);
                    trigger_restart();
                } else if (ev->element_id_hash == H_QUIT || ev->element_id_hash == H_GO_QUIT) {
                    cmd_host_action(SKOLLA_HOST_ACTION_QUIT);
                } else if (ev->element_id_hash == H_UPG0 && g_mode == MODE_LEVELUP) {
                    apply_upgrade(0u);
                } else if (ev->element_id_hash == H_UPG1 && g_mode == MODE_LEVELUP) {
                    apply_upgrade(1u);
                } else if (ev->element_id_hash == H_UPG2 && g_mode == MODE_LEVELUP) {
                    apply_upgrade(2u);
                }
            } else if (ev->event_type == SKOLLA_WASM_UI_EVENT_CHANGE &&
                       (ev->flags & SKOLLA_WASM_UI_FLAG_HAS_FLOAT) != 0u) {
                uint32_t pct = (uint32_t)m_clampf(ev->float_value + 0.5f, 0.0f, 100.0f);
                if (ev->element_id_hash == H_MASTER) {
                    g_vol_master = pct;
                    sync_audio_volumes();
                    char buf[48];
                    char* p = put_str(buf, "Master Volume: "); p = put_u32(p, g_vol_master); p = put_str(p, "%"); *p = 0;
                    cmd_ui_text("lbl_master", buf);
                } else if (ev->element_id_hash == H_MUSIC) {
                    g_vol_music = pct;
                    sync_audio_volumes();
                    char buf[48];
                    char* p = put_str(buf, "Music Volume: "); p = put_u32(p, g_vol_music); p = put_str(p, "%"); *p = 0;
                    cmd_ui_text("lbl_music", buf);
                } else if (ev->element_id_hash == H_SFX) {
                    g_vol_sfx = pct;
                    sync_audio_volumes();
                    char buf[48];
                    char* p = put_str(buf, "SFX Volume: "); p = put_u32(p, g_vol_sfx); p = put_str(p, "%"); *p = 0;
                    cmd_ui_text("lbl_sfx", buf);
                    cmd_audio_play(0u, AUDIO_CLICK, SKOLLA_AUDIO_BUS_UI, 0u, 0.7f, 1.0f);
                }
            }
        }
    }
}

/* Camera height above the ground and distance behind the followed point. */
static void camera_rig(float* height, float* back) {
    *height = g_zoom_idx == 0u ? 17.5f : (g_zoom_idx == 1u ? 23.0f : 30.0f);
    *back = g_zoom_idx == 0u ? 10.5f : (g_zoom_idx == 1u ? 14.0f : 18.5f);
}

/* Ground (y = 0) point under the cursor. The camera has no yaw or roll, so its
   right axis is +X and its up axis is (0, -fz, fy). */
static void mouse_to_ground(float* x, float* z) {
    float h, back;
    camera_rig(&h, &back);
    float dy = CAM_LOOK_Y - h;
    float len = m_sqrtf(dy * dy + back * back);
    float fy = dy / len, fz = -back / len;
    float nx = (2.0f * g_mouse_x / g_view_w - 1.0f) * CAM_TAN_HALF * (g_view_w / g_view_h);
    float ny = (1.0f - 2.0f * g_mouse_y / g_view_h) * CAM_TAN_HALF;
    float ry = fy - fz * ny;
    if (ry > -0.05f) ry = -0.05f;
    float s = h / -ry;
    *x = g_cam_x + nx * s;
    *z = g_cam_z + back + (fz + fy * ny) * s;
}

static void update_camera(float udt) {
    float cam_h, cam_b;
    camera_rig(&cam_h, &cam_b);

    float alpha = 1.0f - (1.0f / (1.0f + udt * 9.0f));
    g_cam_x += (g_px - g_cam_x) * alpha;
    g_cam_z += (g_pz - g_cam_z) * alpha;

    float sx = 0.0f, sz = 0.0f;
    if (g_cam_shake > 0.001f) {
        sx = (rng_f01() * 2.0f - 1.0f) * g_cam_shake;
        sz = (rng_f01() * 2.0f - 1.0f) * g_cam_shake;
        g_cam_shake -= udt * 2.6f;
        if (g_cam_shake < 0.0f) g_cam_shake = 0.0f;
    }

    float ex = g_cam_x + sx;
    float ey = cam_h;
    float ez = g_cam_z + cam_b + sz;
    float tx = g_cam_x;
    float ty = CAM_LOOK_Y;
    float tz = g_cam_z;
    float q[4];
    quat_look_at(ex, ey, ez, tx, ty, tz, q);

    SkollaWasmCommand* c = alloc_cmd(SKOLLA_WASM_CMD_SET_CAMERA);
    if (c) {
        c->u0 = SKOLLA_CAMERA_ACTIVE;
        c->f[0] = ex; c->f[1] = ey; c->f[2] = ez;
        c->f[3] = q[0]; c->f[4] = q[1]; c->f[5] = q[2]; c->f[6] = q[3];
        c->f[7] = CAM_FOV_DEG;
        c->f[8] = 0.2f;  /* near */
        c->f[9] = 200.0f; /* far */
    }
}

/* ---- WASM Exports ---- */
GUEST_EXPORT("wasm_system_descriptor") uint32_t descriptor(void) {
    return (uint32_t)&g_desc;
}

GUEST_EXPORT("wasm_system_bind") void bind(uint32_t ctx_ptr) {
    g_ctx = (SkollaWasmFrameContext*)ctx_ptr;
}

GUEST_EXPORT("wasm_system_update") void update(float dt, uint32_t count) {
    g_arena_cursor = 0u;
    float udt = g_ctx->unscaled_delta_time;
    if (udt > 0.1f) udt = 0.1f;

    /* One-time boot: start looping BGM and sync initial options/HUD */
    if (!g_booted) {
        g_booted = 1u;
        sync_audio_volumes();
        sync_options_labels();
        cmd_audio_play(VOICE_BGM, AUDIO_BGM, SKOLLA_AUDIO_BUS_MUSIC, SKOLLA_AUDIO_PLAY_LOOP, 1.0f, 1.0f);
        set_mode(MODE_PLAYING);
        refresh_hud(0u);
    }

    handle_inputs_and_ui_events();

    const uint32_t* ids = (const uint32_t*)g_ctx->entity_ids_ptr;
    SkollaWasmTransform* trs = (SkollaWasmTransform*)g_ctx->local_transforms_ptr;
    SkollaWasmRenderable* rend = (SkollaWasmRenderable*)g_ctx->renderables_ptr;
    SkollaWasmScriptData* sc = (SkollaWasmScriptData*)g_ctx->script_data_ptr;

    /* Handle full run restart: destroy all non-player/non-obstacle entities */
    if (g_reset_pending) {
        g_reset_pending = 0u;
        for (uint32_t i = 0; i < count; ++i) {
            if (sc[i].kind == KIND_PLAYER) {
                trs[i].px = 0.0f; trs[i].py = 0.0f; trs[i].pz = 0.0f;
                trs[i].qx = 0.0f; trs[i].qy = 0.0f; trs[i].qz = 0.0f; trs[i].qw = 1.0f;
                rend[i].tint_rgba = 0u;
            } else if (sc[i].kind != KIND_OBSTACLE) {
                cmd_destroy(ids[i]);
            }
        }
        update_camera(udt);
        refresh_hud(0u);
        return;
    }

    /* Always keep camera updated smoothly even on paused zoom changes */
    if (g_mode != MODE_PLAYING || dt <= 0.0f) {
        update_camera(udt);
        return;
    }

    if (g_sfx_hit_cd > 0.0f) g_sfx_hit_cd -= dt;
    if (g_sfx_xp_cd > 0.0f)  g_sfx_xp_cd -= dt;
    if (g_invuln > 0.0f)     g_invuln -= dt;

    g_elapsed += dt;
    g_wave = 1u + (uint32_t)(g_elapsed / 25.0f);

    /* ---- Pass 1: Index player, obstacles, enemies, orbs, gems ---- */
    uint32_t player_idx = 0xFFFFFFFFu;
    uint32_t orb_count = 0u;
    uint32_t xp_count = 0u;
    g_obs_count = 0u;
    g_foe_count = 0u;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t k = sc[i].kind;
        if (k == KIND_PLAYER) {
            player_idx = i;
        } else if (k == KIND_OBSTACLE) {
            if (g_obs_count < MAX_CACHED_OBS) {
                g_obs[g_obs_count++] = (ObsInfo){trs[i].px, trs[i].pz, sc[i].f[0] > 0.1f ? sc[i].f[0] : 1.25f};
            }
        } else if (k == KIND_ENEMY) {
            if (g_foe_count < MAX_CACHED_FOES) {
                g_foes[g_foe_count++] = (FoeInfo){i, trs[i].px, trs[i].pz, sc[i].f[3]};
            }
        } else if (k == KIND_ORB) {
            orb_count++;
        } else if (k == KIND_XP) {
            xp_count++;
        }
    }

    /* ---- Pass 2: Player movement & facing ---- */
    if (player_idx != 0xFFFFFFFFu) {
        float mx = 0.0f, mz = 0.0f;
        if (g_key_mask & (1u << 0u)) mz -= 1.0f;
        if (g_key_mask & (1u << 1u)) mz += 1.0f;
        if (g_key_mask & (1u << 2u)) mx -= 1.0f;
        if (g_key_mask & (1u << 3u)) mx += 1.0f;
        if (m_fabsf(g_stick_x) > 0.15f) mx += g_stick_x;
        if (m_fabsf(g_stick_y) > 0.15f) mz -= g_stick_y; /* stick +Y is up -> -Z forward */
        if (g_mouse_move) {
            float gx, gz;
            mouse_to_ground(&gx, &gz);
            float dx = gx - g_px, dz = gz - g_pz;
            float d = m_sqrtf(dx * dx + dz * dz);
            if (d > 0.5f) { /* stand still under the cursor */
                mx += dx / d;
                mz += dz / d;
            }
        }

        float mlen = m_sqrtf(mx * mx + mz * mz);
        float move_speed = 6.2f * (1.0f + (float)(g_lv_speed - 1u) * 0.12f);
        if (mlen > 0.01f) {
            if (mlen > 1.0f) { mx /= mlen; mz /= mlen; }
            g_px += mx * move_speed * dt;
            g_pz += mz * move_speed * dt;
            push_outside_obstacles(&g_px, &g_pz, 0.60f);
            g_pyaw = m_atan2f(-mx, -mz);
        }

        float q[4];
        quat_yaw(g_pyaw, q);
        trs[player_idx].px = g_px;
        trs[player_idx].py = mlen > 0.05f ? m_fabsf(m_sinf(g_elapsed * 12.0f)) * 0.12f : 0.0f;
        trs[player_idx].pz = g_pz;
        trs[player_idx].qx = q[0]; trs[player_idx].qy = q[1];
        trs[player_idx].qz = q[2]; trs[player_idx].qw = q[3];
        /* Red damage flash while invulnerable */
        rend[player_idx].tint_rgba = (g_invuln > 0.35f) ? 0xFF3333FFu : 0u;
    }

    float might_mult = 1.0f + (float)(g_lv_might - 1u) * 0.25f;

    /* ---- Pass 3: Auto-Weapons ---- */
    /* 3a. Magic Wand: fires homing-aimed bolts at nearest enemies */
    g_wand_cd -= dt;
    if (g_wand_cd <= 0.0f && g_foe_count > 0u) {
        float cd = 0.78f - (float)(g_lv_wand - 1u) * 0.08f;
        if (cd < 0.24f) cd = 0.24f;
        g_wand_cd = cd;

        uint32_t shot_count = 1u + (g_lv_wand - 1u) / 2u;
        if (shot_count > 4u) shot_count = 4u;
        uint32_t pierce = (g_lv_wand >= 3u) ? (1u + (g_lv_wand - 3u) / 2u) : 0u;
        float bolt_dmg = (18.0f + (float)(g_lv_wand - 1u) * 5.0f) * might_mult;

        /* Find nearest enemy */
        uint32_t best_k = 0u;
        float best_d2 = 1e20f;
        for (uint32_t k = 0; k < g_foe_count; ++k) {
            float dx = g_foes[k].x - g_px;
            float dz = g_foes[k].z - g_pz;
            float d2 = dx * dx + dz * dz;
            if (d2 < best_d2) { best_d2 = d2; best_k = k; }
        }
        float bdx = g_foes[best_k].x - g_px;
        float bdz = g_foes[best_k].z - g_pz;
        float base_ang = m_atan2f(-bdx, -bdz);

        for (uint32_t s = 0; s < shot_count; ++s) {
            float spread = (shot_count > 1u)
                ? ((float)s - 0.5f * (float)(shot_count - 1u)) * 0.18f
                : 0.0f;
            float ang = base_ang + spread;
            float vx = -m_sinf(ang) * 19.0f;
            float vz = -m_cosf(ang) * 19.0f;
            float q[4];
            quat_yaw(ang, q);
            float f10[10] = {vx, vz, bolt_dmg, 1.8f, 0.48f, 0, 0, 0, 0, 0};
            cmd_spawn_full(ASSET_BOLT, SKOLLA_RENDER_VISIBLE, KIND_BOLT, 0u,
                           g_px, 1.05f, g_pz, q[0], q[1], q[2], q[3],
                           1.0f, 1.0f, 1.0f, pierce, 0u, 0u, f10);
        }
        cmd_audio_play(0u, AUDIO_SHOOT, SKOLLA_AUDIO_BUS_SFX, 0u, 0.45f, 0.95f + rng_f01() * 0.14f);
    }

    /* 3b. Orbital Blades: maintain desired orb entity count */
    uint32_t desired_orbs = g_lv_orbs > 0u ? (1u + g_lv_orbs) : 0u;
    if (desired_orbs > 6u) desired_orbs = 6u;
    if (orb_count < desired_orbs) {
        float f10[10] = {0};
        cmd_spawn_full(ASSET_ORB, SKOLLA_RENDER_VISIBLE, KIND_ORB, 0u,
                       g_px + 3.2f, 1.0f, g_pz, 0.0f, 0.0f, 0.0f, 1.0f,
                       0.95f, 0.95f, 0.95f, orb_count, 0u, 0u, f10);
    }
    g_orb_angle += dt * (2.6f + (float)g_lv_orbs * 0.35f);

    /* 3c. Arcane Nova: periodic AoE shockwave */
    if (g_lv_nova > 0u) {
        g_nova_cd -= dt;
        if (g_nova_cd <= 0.0f) {
            float ncd = 4.6f - (float)(g_lv_nova - 1u) * 0.45f;
            if (ncd < 1.8f) ncd = 1.8f;
            g_nova_cd = ncd;
            float max_r = 4.8f + (float)(g_lv_nova - 1u) * 1.15f;
            float nova_dmg = (26.0f + (float)(g_lv_nova - 1u) * 10.0f) * might_mult;
            float f10[10] = {0.0f, 0.38f, max_r, 0, 0, 0, 0, 0, 0, 0};
            cmd_spawn_full(ASSET_NOVA, SKOLLA_RENDER_VISIBLE, KIND_NOVA, 0u,
                           g_px, 0.35f, g_pz, 0.0f, 0.0f, 0.0f, 1.0f,
                           0.5f, 1.0f, 0.5f, 0u, 0u, 0u, f10);
            cmd_audio_play(0u, AUDIO_SHOOT, SKOLLA_AUDIO_BUS_SFX, 0u, 0.65f, 0.55f);
            g_cam_shake = 0.22f;

            /* Instant AoE damage & radial knockback */
            for (uint32_t k = 0; k < g_foe_count; ++k) {
                uint32_t fi = g_foes[k].idx;
                float dx = trs[fi].px - g_px;
                float dz = trs[fi].pz - g_pz;
                float d2 = dx * dx + dz * dz;
                if (d2 <= max_r * max_r) {
                    float d = m_sqrtf(d2);
                    if (d < 0.01f) { dx = 1.0f; dz = 0.0f; d = 1.0f; }
                    sc[fi].f[0] -= nova_dmg;
                    sc[fi].f[5] = 0.14f; /* white flash */
                    float kb = (sc[fi].u0 == ENEMY_BOSS) ? 3.5f : 11.0f;
                    sc[fi].f[6] += (dx / d) * kb;
                    sc[fi].f[7] += (dz / d) * kb;
                }
            }
        }
    }

    /* ---- Pass 4: Update Projectiles, Orbs, Novas, XP Gems, Hearts ---- */
    float orb_dmg = (16.0f + (float)g_lv_orbs * 6.0f) * might_mult;
    float orb_rad = 3.2f + (float)(g_lv_orbs > 0u ? g_lv_orbs - 1u : 0u) * 0.25f;
    float mag_rad = 3.2f * (1.0f + (float)(g_lv_magnet - 1u) * 0.35f);
    uint32_t orb_seen = 0u;

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t k = sc[i].kind;
        if (k == KIND_BOLT) {
            sc[i].f[3] -= dt;
            trs[i].px += sc[i].f[0] * dt;
            trs[i].pz += sc[i].f[1] * dt;
            uint32_t dead = (sc[i].f[3] <= 0.0f) ||
                            (m_fabsf(trs[i].px) > ARENA_HALF) ||
                            (m_fabsf(trs[i].pz) > ARENA_HALF);
            if (!dead) {
                for (uint32_t fk = 0; fk < g_foe_count; ++fk) {
                    uint32_t fi = g_foes[fk].idx;
                    if (sc[fi].f[0] <= 0.0f) continue;
                    /* A piercing bolt overlaps an enemy for several frames but
                       hits it once: f[5..8] hold the last four hit (entity
                       index + 1, exact in a float). */
                    float tag = (float)((ids[fi] & 0xFFFFFu) + 1u);
                    if (sc[i].f[5] == tag || sc[i].f[6] == tag ||
                        sc[i].f[7] == tag || sc[i].f[8] == tag) continue;
                    float dx = trs[i].px - g_foes[fk].x;
                    float dz = trs[i].pz - g_foes[fk].z;
                    float hr = sc[i].f[4] + g_foes[fk].r;
                    if (dx * dx + dz * dz <= hr * hr) {
                        sc[i].f[5u + (sc[i].u1++ & 3u)] = tag;
                        sc[fi].f[0] -= sc[i].f[2];
                        sc[fi].f[5] = 0.11f; /* hit flash */
                        float kb = (sc[fi].u0 == ENEMY_BOSS) ? 1.0f : 5.5f;
                        float bl = m_sqrtf(sc[i].f[0] * sc[i].f[0] + sc[i].f[1] * sc[i].f[1]);
                        if (bl > 0.1f) {
                            sc[fi].f[6] += (sc[i].f[0] / bl) * kb;
                            sc[fi].f[7] += (sc[i].f[1] / bl) * kb;
                        }
                        if (g_sfx_hit_cd <= 0.0f) {
                            cmd_audio_play(0u, AUDIO_HIT, SKOLLA_AUDIO_BUS_SFX, 0u, 0.45f, 0.9f + rng_f01() * 0.25f);
                            g_sfx_hit_cd = 0.055f;
                        }
                        if (sc[i].u0 > 0u) {
                            sc[i].u0--;
                        } else {
                            dead = 1u;
                            break;
                        }
                    }
                }
            }
            if (dead) cmd_destroy(ids[i]);
        } else if (k == KIND_ORB) {
            float ang = g_orb_angle + (TWO_PI_F * (float)orb_seen) / (float)(desired_orbs > 0u ? desired_orbs : 1u);
            orb_seen++;
            trs[i].px = g_px + m_cosf(ang) * orb_rad;
            trs[i].py = 1.0f;
            trs[i].pz = g_pz + m_sinf(ang) * orb_rad;
            float q[4];
            quat_yaw(ang * 3.0f, q);
            trs[i].qx = q[0]; trs[i].qy = q[1]; trs[i].qz = q[2]; trs[i].qw = q[3];

            for (uint32_t fk = 0; fk < g_foe_count; ++fk) {
                uint32_t fi = g_foes[fk].idx;
                if (sc[fi].f[0] <= 0.0f || sc[fi].f[9] > 0.0f) continue;
                float dx = trs[i].px - g_foes[fk].x;
                float dz = trs[i].pz - g_foes[fk].z;
                float hr = 0.55f + g_foes[fk].r;
                if (dx * dx + dz * dz <= hr * hr) {
                    sc[fi].f[0] -= orb_dmg;
                    sc[fi].f[5] = 0.11f;
                    sc[fi].f[9] = 0.28f; /* per-enemy orb hit cooldown */
                    float d = m_sqrtf(dx * dx + dz * dz);
                    if (d > 0.01f) {
                        sc[fi].f[6] -= (dx / d) * 4.0f;
                        sc[fi].f[7] -= (dz / d) * 4.0f;
                    }
                    if (g_sfx_hit_cd <= 0.0f) {
                        cmd_audio_play(0u, AUDIO_HIT, SKOLLA_AUDIO_BUS_SFX, 0u, 0.4f, 1.15f);
                        g_sfx_hit_cd = 0.06f;
                    }
                }
            }
        } else if (k == KIND_NOVA) {
            sc[i].f[0] += dt;
            float frac = sc[i].f[0] / sc[i].f[1];
            if (frac >= 1.0f) {
                cmd_destroy(ids[i]);
            } else {
                float r = 0.5f + frac * (sc[i].f[2] - 0.5f);
                trs[i].px = g_px;
                trs[i].pz = g_pz;
                trs[i].sx = r; trs[i].sy = 1.0f - frac * 0.5f; trs[i].sz = r;
            }
        } else if (k == KIND_XP) {
            sc[i].f[1] += dt * 3.5f;
            trs[i].py = 0.42f + m_sinf(sc[i].f[1]) * 0.10f;
            float q[4];
            quat_yaw(sc[i].f[1], q);
            trs[i].qx = q[0]; trs[i].qy = q[1]; trs[i].qz = q[2]; trs[i].qw = q[3];

            float dx = g_px - trs[i].px;
            float dz = g_pz - trs[i].pz;
            float d2 = dx * dx + dz * dz;
            if (d2 < mag_rad * mag_rad) {
                float d = m_sqrtf(d2);
                if (d < 0.78f) {
                    g_xp += sc[i].f[0];
                    cmd_destroy(ids[i]);
                    if (g_sfx_xp_cd <= 0.0f) {
                        float pit = 0.92f + (float)(g_xp_pitch_streak % 7u) * 0.07f;
                        g_xp_pitch_streak++;
                        cmd_audio_play(0u, AUDIO_XP, SKOLLA_AUDIO_BUS_SFX, 0u, 0.42f, pit);
                        g_sfx_xp_cd = 0.06f;
                    }
                } else {
                    float pull = 12.5f * dt / d;
                    trs[i].px += dx * pull;
                    trs[i].pz += dz * pull;
                }
            }
        } else if (k == KIND_HEART) {
            sc[i].f[1] += dt * 3.0f;
            trs[i].py = 0.35f + m_sinf(sc[i].f[1]) * 0.12f;
            float q[4];
            quat_yaw(sc[i].f[1] * 0.8f, q);
            trs[i].qx = q[0]; trs[i].qy = q[1]; trs[i].qz = q[2]; trs[i].qw = q[3];

            float dx = g_px - trs[i].px;
            float dz = g_pz - trs[i].pz;
            if (dx * dx + dz * dz < 1.15f * 1.15f) {
                g_hp += sc[i].f[0];
                if (g_hp > g_max_hp) g_hp = g_max_hp;
                cmd_destroy(ids[i]);
                cmd_audio_play(0u, AUDIO_XP, SKOLLA_AUDIO_BUS_SFX, 0u, 0.7f, 0.75f);
            }
        }
    }

    /* ---- Pass 5: Enemy AI, Separation, Contact Damage, Death & Drops ---- */
    uint32_t alive_foes = 0u;
    for (uint32_t fk = 0; fk < g_foe_count; ++fk) {
        uint32_t i = g_foes[fk].idx;
        if (sc[i].f[0] <= 0.0f) {
            /* Enemy defeated */
            g_kills++;
            uint32_t arch = sc[i].u0;
            if (xp_count < MAX_XP_GEMS) {
                if (arch == ENEMY_BOSS) {
                    spawn_xp_gem(trs[i].px, trs[i].pz, 22.0f, 2u);
                    float hf[10] = {30.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                    cmd_spawn_full(ASSET_HEART, SKOLLA_RENDER_VISIBLE, KIND_HEART, 0u,
                                   trs[i].px + 0.9f, 0.4f, trs[i].pz, 0, 0, 0, 1,
                                   1.1f, 1.1f, 1.1f, 0u, 0u, 0u, hf);
                } else if (arch == ENEMY_SKELETON) {
                    spawn_xp_gem(trs[i].px, trs[i].pz, 5.0f, 1u);
                } else {
                    spawn_xp_gem(trs[i].px, trs[i].pz, 2.0f, 0u);
                }
                xp_count++;
            }
            if (arch != ENEMY_BOSS && (rng_next() % 38u) == 0u) {
                float hf[10] = {22.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                cmd_spawn_full(ASSET_HEART, SKOLLA_RENDER_VISIBLE, KIND_HEART, 0u,
                               trs[i].px, 0.4f, trs[i].pz, 0, 0, 0, 1,
                               1.0f, 1.0f, 1.0f, 0u, 0u, 0u, hf);
            }
            cmd_destroy(ids[i]);
            if (g_sfx_hit_cd <= 0.02f) {
                cmd_audio_play(0u, AUDIO_KILL, SKOLLA_AUDIO_BUS_SFX, 0u, 0.50f, 0.9f + rng_f01() * 0.25f);
                g_sfx_hit_cd = 0.05f;
            }
            continue;
        }

        alive_foes++;
        if (sc[i].f[9] > 0.0f) sc[i].f[9] -= dt;

        /* Hit flash tint (bright red-white flash on damage, 0xAABBGGRR) */
        if (sc[i].f[5] > 0.0f) {
            sc[i].f[5] -= dt;
            rend[i].tint_rgba = 0xFF6666FFu;
        } else {
            rend[i].tint_rgba = 0u;
        }

        /* Steer toward player */
        float dx = g_px - trs[i].px;
        float dz = g_pz - trs[i].pz;
        float dist = m_sqrtf(dx * dx + dz * dz);
        float vx = 0.0f, vz = 0.0f;
        if (dist > 0.01f) {
            vx = (dx / dist) * sc[i].f[2];
            vz = (dz / dist) * sc[i].f[2];
        }

        /* Soft enemy-enemy separation (windowed neighbor check keeps O(N) fast) */
        uint32_t sep_start = fk > 10u ? fk - 10u : 0u;
        uint32_t sep_end = fk + 10u < g_foe_count ? fk + 10u : g_foe_count;
        for (uint32_t ok = sep_start; ok < sep_end; ++ok) {
            if (ok == fk) continue;
            float sx = trs[i].px - g_foes[ok].x;
            float sz = trs[i].pz - g_foes[ok].z;
            float min_s = sc[i].f[3] + g_foes[ok].r;
            float sd2 = sx * sx + sz * sz;
            if (sd2 > 1e-5f && sd2 < min_s * min_s) {
                float sd = m_sqrtf(sd2);
                float push = (min_s - sd) * 3.8f / sd;
                vx += sx * push;
                vz += sz * push;
            }
        }

        /* Apply knockback decay */
        vx += sc[i].f[6];
        vz += sc[i].f[7];
        float decay = m_clampf(1.0f - dt * 9.0f, 0.0f, 1.0f);
        sc[i].f[6] *= decay;
        sc[i].f[7] *= decay;

        trs[i].px += vx * dt;
        trs[i].pz += vz * dt;
        push_outside_obstacles(&trs[i].px, &trs[i].pz, sc[i].f[3]);

        /* Subtle hop/hover animation & face player */
        sc[i].f[8] += dt * (sc[i].u0 == ENEMY_BAT ? 9.0f : 6.0f);
        if (sc[i].u0 == ENEMY_SLIME) {
            trs[i].py = m_fabsf(m_sinf(sc[i].f[8])) * 0.25f;
        } else if (sc[i].u0 == ENEMY_BAT) {
            trs[i].py = m_sinf(sc[i].f[8]) * 0.18f;
        } else {
            trs[i].py = m_fabsf(m_sinf(sc[i].f[8])) * 0.09f;
        }

        float eyaw = m_atan2f(-dx, -dz);
        float q[4];
        quat_yaw(eyaw, q);
        trs[i].qx = q[0]; trs[i].qy = q[1]; trs[i].qz = q[2]; trs[i].qw = q[3];

        /* Player contact damage */
        float hit_r = 0.58f + sc[i].f[3];
        if (dist < hit_r && g_invuln <= 0.0f) {
            g_hp -= sc[i].f[4];
            g_invuln = 0.55f;
            g_cam_shake = 0.42f;
            cmd_audio_play(0u, AUDIO_HURT, SKOLLA_AUDIO_BUS_SFX, 0u, 0.78f, 1.0f);
            if (g_hp <= 0.0f) {
                g_hp = 0.0f;
                char gbuf[96];
                uint32_t secs = (uint32_t)g_elapsed;
                char* p = put_str(gbuf, "Time ");
                p = put_u32_2(p, secs / 60u); *p++ = ':'; p = put_u32_2(p, secs % 60u);
                p = put_str(p, "  |  Level "); p = put_u32(p, g_level);
                p = put_str(p, "  |  Kills "); p = put_u32(p, g_kills);
                *p = 0;
                cmd_ui_text("gameover_stats", gbuf);
                refresh_hud(alive_foes);
                set_mode(MODE_GAMEOVER);
                update_camera(udt);
                return;
            }
        }
    }

    /* ---- Pass 6: Wave Enemy Spawner ---- */
    g_spawn_cd -= dt;
    if (g_spawn_cd <= 0.0f && alive_foes < MAX_ENEMIES) {
        float interval = 1.05f - (float)(g_wave - 1u) * 0.10f;
        if (interval < 0.22f) interval = 0.22f;
        g_spawn_cd = interval;

        uint32_t batch = 1u + (g_wave / 2u);
        if (batch > 4u) batch = 4u;
        for (uint32_t b = 0; b < batch && alive_foes + b < MAX_ENEMIES; ++b) {
            uint32_t r = rng_next() % 100u;
            uint32_t arch = ENEMY_SLIME;
            if (g_wave >= 2u && r < 34u)      arch = ENEMY_BAT;
            else if (g_wave >= 3u && r < 58u) arch = ENEMY_SKELETON;
            else if (g_wave == 1u && r < 22u) arch = ENEMY_BAT;
            spawn_enemy(arch);
        }
    }

    if (g_elapsed >= g_next_boss_time && alive_foes < MAX_ENEMIES) {
        g_next_boss_time += 45.0f;
        spawn_enemy(ENEMY_BOSS);
    }

    /* ---- Pass 7: Level-Up check, Camera & Throttled HUD update ---- */
    /* Checked every frame, not only on pickup: XP left over from one level-up
       may already pay for the next. */
    if (g_xp >= g_xp_next) {
        g_xp -= g_xp_next;
        g_level++;
        g_xp_next = 10.0f + (float)(g_level - 1u) * 7.0f + (float)((g_level - 1u) * (g_level - 1u)) * 1.1f;
        refresh_hud(alive_foes);
        open_level_up();
    } else {
        g_hud_refresh -= dt;
        if (g_hud_refresh <= 0.0f) {
            g_hud_refresh = 0.12f;
            refresh_hud(alive_foes);
        }
    }

    update_camera(udt);
}
