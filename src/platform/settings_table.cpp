// The settings the start-up screen (src/launcher) shows, after NFSUG2_VITA's table (MIT): type, range, default,
// group and description. Keys missing here stay in nfscvita.cfg untouched.

#include <platform/settings.h>
#include <cstring>
#include <strings.h>

namespace pf
{

namespace
{

using T = SettingType;
using G = SettingGroup;
const unsigned DS = SettingNeedsDevSettings, DT = SettingNeedsDevTools, OFF = SettingOff, AUTO = SettingAuto,
               HOST = SettingHostOnly, SHADOWBUILD = SettingNeedsShadowBuild;

#define BOOL(key, grp, def, desc, flags) { key, T::Bool, G::grp, def, 0, 1, 1, nullptr, desc, flags }
#define INT(key, grp, def, lo, hi, step, desc, flags) { key, T::Int, G::grp, def, lo, hi, step, nullptr, desc, flags }
#define ENUM(key, grp, def, names, desc, flags) { key, T::Enum, G::grp, def, 0, 0, 0, names, desc, flags }
#define STR(key, grp, def, desc, flags) { key, T::String, G::grp, 0, 0, 0, 0, def, desc, flags }
#define NATIVE(key, what) BOOL(key, Developer, 1, "Native version of " what "; off runs the translated original.", DS)
#define NATIVE_ALWAYS(key, what) BOOL(key, Developer, 1, "Native version of " what "; off runs the translated original.", 0)
#define FAST(key, what) BOOL(key, Developer, 1, "Fast path for " what "; off uses the plain one.", DS)

const Setting s_table[] =
{
    // ---- General ----
    BOOL("show_configurator_on_boot", General, 0, "Show the start-up screen (press START to configure) before the game boots. The LiveArea's Settings button opens this screen either way.", 0),
    ENUM("cpu_clock", General, 0, "0|333|444|500", "CPU clock set at start in MHz; 0 leaves it to PSVshell. 500 is fastest and uses more battery.", 0),
    BOOL("skip_movies", General, 1, "Skip the movies (the game's decoder is too slow on the Vita in this version).", 0),
    BOOL("console_log", General, 0, "Also print the log to a debug console.", 0),

    // ---- Display ----
    ENUM("frame_rate", Display, 0, "30|60", "30 locks to 30 fps for steady pacing; 60 shows each frame for one vblank.", 0),
    ENUM("gfx_detail", Display, 0, "low|medium|high", "The game's detail preset, applied on the next start after a change; higher is slower. Video menu changes are kept until then.", 0),
    BOOL("game_gamma", Display, 1, "Apply the game's Brightness option (Options, Video) to the picture.", 0),
    BOOL("widescreen", Display, 1, "16:9 picture; off is the original 4:3 stretched.", 0),
    BOOL("hud_widescreen", Display, 1, "HUD laid out for 16:9.", 0),
    BOOL("menu_widescreen", Display, 1, "Menus laid out for 16:9.", 0),
    ENUM("fit_4_3", Display, 0, "stretch|pillarbox", "How a 4:3 picture fills the screen: stretched, or with black bars.", 0),
    BOOL("post_effects", Display, 1, "The PC's colour grading, bloom glow and vignette (visual treatment); off shows the plain scene.", 0),
    INT("widescreen_fov", Display, 1, 0, 2, 1, "Field of view in 16:9: 0 the PC's hor+ view, 1 wider (default), 2 widest.", 0),
    BOOL("headlights", Display, 1, "The player's headlight lights the road and scenery.", 0),
    BOOL("carbon_particles", Display, 1, "Smoke, sparks and light flares drawn with the port's shaders; off uses a plainer fallback.", 0),
    BOOL("carbon_sky", Display, 1, "The PC's moving sky with clouds; off draws the simpler sky.", 0),
    BOOL("car_reflections", Display, 1, "The car environment reflections; off is faster but cars look flat in dark streets.", 0),
    INT("envmap_interval", Display, 3, 1, 6, 1, "The car reflection's six faces are redrawn over this many frames; 1 is every frame (slowest).", 0),
    ENUM("scenery_scale", Display, 0, "0.5|0.6|0.7|0.8|0.9|1", "Small or distant scenery is skipped earlier below 1 (the game's own value); lower is faster.", 0),

    // ---- Controls ----
    BOOL("ug2_layout", Controls, 1, "The Vita button layout of the README; off is the game's generic controller layout.", 0),
    BOOL("rear_touch", Controls, 1, "Rear touch inputs: look back, camera, the map and menu cursor.", 0),

    // ---- Audio ----
    ENUM("audio_max_rate", Audio, 1, "22050|24000|32000|44100|48000", "Sound mixing rate in Hz; higher sounds better and costs speed.", 0),

    // ---- Performance ----
    BOOL("use_core3", Performance, 1, "Use the Vita's fourth CPU core when CapUnlocker opens it.", 0),
    INT("stream_track_kb", Performance, 46000, 30000, 60000, 1000, "Track streaming pool in KB; larger can crash at the career start.", 0),
    INT("stream_subpool_kb", Performance, 46000, 30000, 60000, 1000, "Streaming sub-pool in KB (cars and the track); smaller can stop a race with top-tier cars from loading.", 0),
    INT("audio_pool_kb", Performance, 32768, 16384, 32768, 1024, "Audio pool in KB; smaller frees memory but sounds may drop.", 0),
    INT("texture_cache_mb", Performance, 12, 0, 64, 1, "Memory for kept texture levels in MB.", 0),

    // ---- Developer ----
    BOOL("boot_race", Developer, 0, "Skip the menus and start a test race.", 0),
    BOOL("ai_drive", Developer, 0, "An AI drives the player's car.", 0),
    BOOL("timing_log", Developer, 0, "Log frame timing every 10 s.", 0),
    BOOL("load_trace", Developer, 0, "Log the loader's queue.", 0),
    BOOL("file_log", Developer, 0, "Log file reads.", 0),
    INT("screenshot_every", Developer, 0, 0, 10000, 50, "Save a screenshot every N frames; 0 is off.", 0),
    ENUM("flush_offload", Developer, 0, "async|off|on", "Draw lists on the Direct3D queue thread (async), on the game thread (off) or a waited worker (on).", 0),
    ENUM("d3d_defer", Developer, 0, "thread|off|inline", "Direct3D calls on the queue thread.", 0),
    BOOL("flush_view_copies", Developer, 1, "Each queued draw list uses a copy of the views made when it was queued.", 0),
    ENUM("flush_fence", Developer, 0, "render|present", "When queued draw lists must be done: before the next render pass, or at Present.", 0),
};

#undef BOOL
#undef INT
#undef ENUM
#undef STR
#undef NATIVE
#undef NATIVE_ALWAYS
#undef FAST

const SettingAlias s_aliases[] =
{
    { "show_startup_screen", "show_configurator_on_boot" },
};

}

const Setting* settingsTable(int* count)
{
    *count = int(sizeof(s_table) / sizeof(s_table[0]));
    return s_table;
}

const Setting* findSetting(const char* key)
{
    for (const Setting& setting : s_table)
    {
        if (strcmp(setting.key, key) == 0)
            return &setting;
    }
    return nullptr;
}

const char* settingGroupName(SettingGroup group)
{
    static const char* const Names[] = { "General", "Display", "Controls", "Audio", "Performance", "Developer" };
    return group < SettingGroup::Count ? Names[int(group)] : "";
}

bool settingReadInThisBuild(const Setting& setting)
{
    unsigned missing = 0;
#ifndef DEV_SETTINGS
    missing |= SettingNeedsDevSettings;
#endif
#ifndef DEV_TOOLS
    missing |= SettingNeedsDevTools;
#endif
#ifndef NFSU_HOST
    missing |= SettingHostOnly;
#endif
#ifndef NFSU_NATIVE_SHADOW
    missing |= SettingNeedsShadowBuild;
#endif
    return (setting.flags & missing) == 0;
}

const SettingAlias* settingAliases(int* count)
{
    *count = int(sizeof(s_aliases) / sizeof(s_aliases[0]));
    return s_aliases;
}

const char* canonicalKey(const char* key)
{
    for (const SettingAlias& alias : s_aliases)
    {
        if (strcmp(alias.oldKey, key) == 0)
            return alias.key;
    }
    return key;
}

const char* oldKeyOf(const char* key)
{
    for (const SettingAlias& alias : s_aliases)
    {
        if (strcmp(alias.key, key) == 0)
            return alias.oldKey;
    }
    return nullptr;
}

int enumCount(const Setting& setting)
{
    if (setting.type != SettingType::Enum)
        return 0;
    int count = 1;
    for (const char* p = setting.text; *p; ++p)
        count += *p == '|';
    return count;
}

std::string enumName(const Setting& setting, int index)
{
    if (setting.type != SettingType::Enum || index < 0)
        return std::string();
    const char* p = setting.text;
    for (int i = 0; i < index && p; ++i)
    {
        p = strchr(p, '|');
        p = p ? p + 1 : nullptr;
    }
    if (!p)
        return std::string();
    const char* end = strchr(p, '|');
    return end ? std::string(p, end) : std::string(p);
}

int enumIndex(const Setting& setting, const char* name)
{
    const int count = enumCount(setting);
    for (int i = 0; i < count; ++i)
    {
        if (strcasecmp(enumName(setting, i).c_str(), name) == 0)
            return i;
    }
    return -1;
}

std::string defaultText(const Setting& setting)
{
    if (setting.flags & SettingAuto)
        return "auto";
    switch (setting.type)
    {
    case SettingType::Bool:
        return setting.def ? "on" : "off";
    case SettingType::Int:
        return std::to_string(setting.def);
    case SettingType::Enum:
        return enumName(setting, setting.def);
    case SettingType::String:
        return setting.text;
    }
    return std::string();
}

}
