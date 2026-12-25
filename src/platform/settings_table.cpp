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
    BOOL("update_check", General, 1, "At start, look for a newer release on GitHub (Wi-Fi only) and offer to download and install it.", 0),
    BOOL("plugin_check", General, 1, "Before the game starts, warn when CapUnlocker, PSVshell or DMR is missing from the *KERNEL section of tai config.txt.", 0),
    ENUM("language", General, 0, "auto|english|english_uk|french|german|italian|spanish|mexican|dutch|swedish|danish|finnish|polish|hungarian|czech", "Text language of the menus and subtitles. auto takes English when its files are in LANGUAGES, else the language your copy has. Voices always come from your copy's SOUND/SPEECH files.", 0),
    ENUM("skip_movies", General, 0, "auto|on|off", "Skip the movies. auto plays them when MOVIES holds the .mp4 copies made by the PC movie converter (full speed) and skips them otherwise; off plays them anyway (about half speed without the .mp4 copies).", 0),
    BOOL("console_log", General, 0, "Also print the log to a debug console.", 0),

    // ---- Display ----
    ENUM("frame_rate", Display, 0, "30|60", "30 locks to 30 fps for steady pacing; 60 shows each frame for one vblank.", 0),
    ENUM("gfx_detail", Display, 0, "low|medium|high", "The game's detail preset, applied on the next start after a change; higher is slower. Video menu changes are kept until then.", 0),
    ENUM("shader_detail", Display, 1, "vita|game", "Shader detail of the world. game (default) keeps the Video menu's choice: the Medium and High presets draw per-pixel road lighting with the headlight beam (about 1 fps slower on High); vita keeps the lower level of the Low preset, also after a change in the Video menu.", 0),
    ENUM("motion_blur", Display, 0, "off|game", "Motion blur in races (High preset). It adds about 40 render passes a frame: a High race runs at about 26 fps without it and 20 with it; game keeps the Video menu's choice.", 0),
    ENUM("racing_resolution", Display, 0, "640x480|960x544|manual", "Resolution races are drawn in. 640x480 and 960x544 (the Vita's screen) are fixed: the Video menu cannot change them. manual takes the Video menu's choice (up to 1280x960); bigger sizes cost a lot of speed for little sharpness on the Vita's screen.", 0),
    BOOL("game_gamma", Display, 1, "Apply the game's Brightness option (Options, Video) to the picture.", 0),
    BOOL("widescreen", Display, 1, "16:9 picture; off is the original 4:3 stretched.", 0),
    BOOL("hud_widescreen", Display, 1, "HUD laid out for 16:9.", 0),
    BOOL("menu_widescreen", Display, 1, "Menus laid out for 16:9.", 0),
    ENUM("fit_4_3", Display, 0, "stretch|pillarbox", "How a 4:3 picture fills the screen: stretched, or with black bars.", 0),
    BOOL("post_effects", Display, 1, "The PC's colour grading, bloom glow and vignette (visual treatment); off shows the plain scene.", 0),
    BOOL("console_lighting", Display, 1, "The Xbox 360 lighting that PC players add with the FusionFix / WidescreenFix mod; off is the plain PC lighting.", 0),
    BOOL("console_gamma", Display, 1, "The console contrast curve of the same mod: deeper shadows, richer colours.", 0),
    BOOL("road_lighting", Display, 1, "Medium and High presets: per-pixel road lighting with the headlight beams and wet reflections (about 1 fps slower on High).", 0),
    BOOL("fog", Display, 1, "The game's distance fog (distant buildings fade into the night haze); off leaves them dark.", 0),
    INT("widescreen_fov", Display, 1, 0, 2, 1, "Field of view in 16:9: 0 the PC's hor+ view, 1 wider (default), 2 widest.", 0),
    BOOL("headlights", Display, 1, "The player's headlight lights the road and scenery.", 0),
    BOOL("carbon_particles", Display, 1, "Smoke, sparks and light flares drawn with the port's shaders; off uses a plainer fallback.", 0),
    BOOL("carbon_sky", Display, 1, "The PC's moving sky with clouds; off draws the simpler sky.", 0),
    BOOL("car_reflections", Display, 1, "The car environment reflections; off is faster but cars look flat in dark streets.", 0),
    INT("envmap_interval", Display, 3, 1, 6, 1, "The car reflection's six faces are redrawn over this many frames; 1 is every frame (slowest).", 0),
    ENUM("scenery_scale", Display, 0, "0.5|0.6|0.7|0.8|0.9|1", "Small or distant scenery is skipped earlier below 1 (the game's own value); lower is faster.", 0),

    // ---- Controls ----
    BOOL("ug2_layout", Controls, 1, "The Vita button layout of the README; off is the game's generic controller layout.", 0),
    ENUM("button_layout", Controls, 0, "settings|game", "Who sets the buttons: settings uses the button settings below (the game's Controls screen cannot change them); game leaves them to the Controls screen. The touch zones always come from these settings.", 0),
    ENUM("btn_cross", Controls, 5, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Cross while driving (button_layout=settings).", 0),
    ENUM("btn_cross_menu", Controls, 5, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Cross in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_circle", Controls, 7, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Circle while driving (button_layout=settings).", 0),
    ENUM("btn_circle_menu", Controls, 6, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Circle in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_square", Controls, 8, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Square while driving (button_layout=settings).", 0),
    ENUM("btn_square_menu", Controls, 13, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Square in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_triangle", Controls, 9, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Triangle while driving (button_layout=settings).", 0),
    ENUM("btn_triangle_menu", Controls, 14, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Triangle in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_l", Controls, 2, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "L while driving (button_layout=settings).", 0),
    ENUM("btn_l_menu", Controls, 8, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "L in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_r", Controls, 1, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "R while driving (button_layout=settings).", 0),
    ENUM("btn_r_menu", Controls, 9, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "R in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_select", Controls, 10, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Select (taps only) while driving (button_layout=settings).", 0),
    ENUM("btn_select_menu", Controls, 10, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Select (taps only) in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_start", Controls, 15, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Start while driving (button_layout=settings).", 0),
    ENUM("btn_start_menu", Controls, 7, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Start in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_up", Controls, 12, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "D-pad up while driving (button_layout=settings).", 0),
    ENUM("btn_up_menu", Controls, 3, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "D-pad up in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_down", Controls, 6, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "D-pad down while driving (button_layout=settings).", 0),
    ENUM("btn_down_menu", Controls, 4, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "D-pad down in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_left", Controls, 11, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "D-pad left while driving (button_layout=settings).", 0),
    ENUM("btn_left_menu", Controls, 1, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "D-pad left in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    ENUM("btn_right", Controls, 0, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "D-pad right while driving (button_layout=settings).", 0),
    ENUM("btn_right_menu", Controls, 2, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "D-pad right in menus (button_layout=settings; select, l2_r2, l3_r3, square, triangle are the console prompts' extra buttons).", 0),
    INT("left_stick_deadzone", Controls, 8, 0, 50, 1, "Left stick dead zone in percent: movement inside it counts as centred. Raise it if the car or cursor drifts.", 0),
    INT("right_stick_deadzone", Controls, 8, 0, 50, 1, "Right stick dead zone in percent.", 0),
    INT("left_stick_outer", Controls, 94, 51, 100, 1, "Left stick: from this deflection in percent on it counts as full.", 0),
    INT("right_stick_outer", Controls, 94, 51, 100, 1, "Right stick: from this deflection in percent on it counts as full.", 0),
    INT("stick_curve", Controls, 60, 0, 100, 5, "Stick response: 100 is linear, lower is finer near the centre.", 0),
    ENUM("button_prompts", Controls, 0, "console|pc", "Button prompts in the menus: console shows the console versions' prompts with PlayStation buttons when GLOBAL/XtendedInputButtons.tpk is there (the README's button icons; without it the PC's keys stay); pc keeps the PC's keys.", 0),
    ENUM("text_entry", Controls, 1, "vita|console", "Typing names (profile, ghost): vita opens the Vita's keyboard; console the game's own on-screen keyboard from the console versions (d-pad or stick to move, Cross types, Circle deletes or, on an empty field, cancels, Start accepts).", 0),
    BOOL("front_touch", Controls, 1, "Front touch screen inputs; off ignores it (the zones below).", 0),
    BOOL("rear_touch", Controls, 1, "Rear touch panel inputs; off ignores it (the zones below).", 0),
    INT("front_touch_dead_border", Controls, 5, 0, 40, 1, "Touch screen: a border this wide (percent of the screen) along its edges presses no touch zone, for fingers resting there. The menu cursor still reaches the edges.", 0),
    INT("front_touch_dead_middle", Controls, 0, 0, 40, 1, "Touch screen: a strip this wide (percent) down the middle, between the left and right half, presses neither.", 0),
    INT("rear_touch_dead_border", Controls, 0, 0, 40, 1, "Rear touch: a border this wide (percent of the panel) along its edges presses no corner, for the fingers holding the Vita.", 0),
    INT("rear_touch_dead_middle", Controls, 0, 0, 40, 1, "Rear touch: strips this wide (percent) across the middle, between the four corners, press none.", 0),
    ENUM("touch_front_menu", Controls, 0, "cursor|off", "Front touch screen in menus and maps: cursor puts the cursor where the finger is (a tap clicks, the screen's edges scroll the map).", 0),
    INT("pointer_hide_s", Controls, 3, 0, 30, 1, "Seconds without touch or right stick after which the mouse arrow in the menus is hidden (0: always shown).", 0),
    ENUM("touch_front_left", Controls, 14, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Front touch screen, left half, while driving.", 0),
    ENUM("touch_front_right", Controls, 13, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Front touch screen, right half, while driving.", 0),
    ENUM("touch_rear_ul", Controls, 0, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Rear touch, upper left corner, while driving.", 0),
    ENUM("touch_rear_ur", Controls, 0, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Rear touch, upper right corner, while driving.", 0),
    ENUM("touch_rear_ll", Controls, 0, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Rear touch, lower left corner, while driving.", 0),
    ENUM("touch_rear_lr", Controls, 0, "none|gas|brake|steer_left|steer_right|handbrake|speedbreaker|nitrous|shift_down|shift_up|reset_car|crew|engage_event|camera|look_back|pause", "Rear touch, lower right corner, while driving.", 0),
    ENUM("touch_rear_ul_menu", Controls, 11, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Rear touch, upper left corner, in menus (l2_r2: the console prompts' L2 / R2; select, l3_r3, square, triangle: the other prompts' buttons).", 0),
    ENUM("touch_rear_ur_menu", Controls, 11, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Rear touch, upper right corner, in menus.", 0),
    ENUM("touch_rear_ll_menu", Controls, 12, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Rear touch, lower left corner, in menus (l3_r3: the console prompts' L3 / R3).", 0),
    ENUM("touch_rear_lr_menu", Controls, 12, "none|move_left|move_right|move_up|move_down|accept|back|start|menu_l|menu_r|select|l2_r2|l3_r3|square|triangle", "Rear touch, lower right corner, in menus.", 0),

    // ---- Audio ----
    ENUM("audio_max_rate", Audio, 0, "16000|22050|24000|32000|44100|48000", "Sound mixing rate in Hz; higher sounds better and costs speed; above 16000 the sound can repeat in busy races.", 0),

    // ---- Performance ----
    BOOL("use_core3", Performance, 1, "Use the Vita's fourth CPU core when CapUnlocker opens it.", 0),
    INT("stream_track_kb", Performance, 64000, 30000, 64000, 1000, "Track streaming pool in KB (6000 more with the DMR plugin, which makes the PC's 70000).", 0),
    BOOL("load_slice", Performance, 1, "Spread loading of streamed track sections over several frames while driving (fewer hitches).", 0),
    INT("load_slice_ms", Performance, 4, 1, 50, 1, "Loading time per frame in ms for load_slice (between chunks, so single frames can take longer).", 0),
    INT("race_traffic", Performance, 100, 0, 100, 10, "Traffic in races, in percent of the race's own traffic setting (free roam is not changed).", 0),
    INT("race_ai_skip", Performance, 1, 1, 4, 1, "Far race opponents think only every Nth frame (1 = every frame); their physics still runs every frame.", 0),
    INT("race_ai_near", Performance, 50, 0, 500, 10, "race_ai_skip leaves opponents closer than this many metres alone.", 0),
    INT("race_car_lod", Performance, 0, 0, 2, 1, "Race opponents use car models this many detail levels lower (0 = off).", 0),
    INT("stream_subpool_kb", Performance, 46000, 30000, 60000, 1000, "Car part of the streaming pool in KB; smaller can stop a race with top-tier cars from loading.", 0),
    INT("audio_pool_kb", Performance, 32768, 16384, 32768, 1024, "Audio pool in KB; smaller frees memory but sounds may drop.", 0),
    INT("texture_cache_mb", Performance, 12, 0, 64, 1, "Memory for kept texture levels in MB.", 0),

    // ---- Developer ----
    BOOL("boot_race", Developer, 0, "Skip the menus and start a test race.", 0),
    BOOL("ai_drive", Developer, 0, "An AI drives the player's car.", 0),
    BOOL("timing_log", Developer, 0, "Log frame timing every 10 s.", 0),
    BOOL("core_probe", Developer, 0, "Measure each core's free time (timing_log=on; spinning threads, tests only).", 0),
    BOOL("load_trace", Developer, 0, "Log the loader's queue.", 0),
    BOOL("file_log", Developer, 0, "Log file reads.", 0),
    INT("screenshot_every", Developer, 0, 0, 10000, 50, "Save a screenshot every N frames; 0 is off.", 0),
    ENUM("flush_offload", Developer, 0, "async|off|on", "Draw lists on the Direct3D queue thread (async), on the game thread (off) or a waited worker (on).", 0),
    ENUM("display_thread", Developer, 2, "off|on|overlap", "The game's display call on a thread of its own: waited for (on) or overlapping the next game frame (overlap, default).", 0),
    ENUM("sound_thread", Developer, 0, "off|inorder|display|after_display|next_flush", "EAXSound::Update of race frames on a thread of its own; the game thread waits for it at once, before or after the display call, or at the next event flush.", 0),
    INT("sound_core", Developer, 0, 0, 3, 1, "Core of the sound update thread (sound_thread); 3 needs CapUnlocker.", 0),
    INT("display_core", Developer, 0, 0, 3, 1, "Core of the display thread (display_thread=on); 0 is the game thread's, 3 needs CapUnlocker.", 0),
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
