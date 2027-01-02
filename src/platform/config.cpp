#include <platform/config.h>
#include <platform/log.h>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace pf
{

namespace
{

const int MaxEntries = 160;   // every button and touch zone has two settings
const int MaxKey     = 32;
const int MaxValue   = 1024;  // fe_bot rule lists are long
const int MaxLine    = 1024;

// Every setting the game reads; other keys are reported as unknown.
const char* const Known[] =
{
    // Player settings.
    "show_configurator_on_boot", "widescreen", "hud_widescreen", "menu_widescreen", "button_prompts", "text_entry", "fit_4_3", "frame_rate", "car_reflection_interval", "rear_touch", "front_touch", "touch_front_menu", "front_touch_dead_border", "front_touch_dead_middle", "rear_touch_dead_border", "rear_touch_dead_middle", "touch_front_left", "touch_front_right", "touch_rear_ul", "touch_rear_ur", "touch_rear_ll", "touch_rear_lr", "touch_rear_ul_menu", "touch_rear_ur_menu", "touch_rear_ll_menu", "touch_rear_lr_menu", "button_layout", "btn_cross", "btn_circle", "btn_square", "btn_triangle", "btn_l", "btn_r", "btn_select", "btn_start", "btn_up", "btn_down", "btn_left", "btn_right", "btn_cross_menu", "btn_circle_menu", "btn_square_menu", "btn_triangle_menu", "btn_l_menu", "btn_r_menu", "btn_select_menu", "btn_start_menu", "btn_up_menu", "btn_down_menu", "btn_left_menu", "btn_right_menu", "left_stick_deadzone", "right_stick_deadzone", "left_stick_outer", "right_stick_outer", "stick_curve", "phycont_reserve_kb", "cdram_reserve_kb", "debug_decoder_probe", "debug_decoder_probe_race", "audio_resample_native", "movie_copy", "movie_decoder_keep", "movie_decoder_size", "movies", "online", "skip_movies", "language", "city_packs", "arena_shrink_kb", "pointer_hide_s", "keyboard_subtitle", "load_slice", "load_slice_ms", "load_slice_near_ms", "stream_order", "stream_ahead", "stream_ahead_s", "stream_ahead_m", "stream_refill", "stream_log", "stream_ab", "stream_ab_first", "native_solids", "load_slice_check", "load_slice_trace", "race_traffic", "race_lod_trace", "race_ai_skip", "race_ai_near", "race_car_lod", "engine_audio_lod", "engine_audio_log", "overlap_audit", "sim_adaptive_ms", "timeline", "timeline_events", "timeline_seconds", "timeline_delay", "timeline_start", "plugin_check", "update_check", "update_force",
    // Direct boot into a SkipFE race (src/nfsc/main.cpp).
    "boot_race", "boot_track", "boot_opponents", "boot_car", "boot_traffic", "ai_drive", "fe_bot", "fe_bot_step_ms", "fe_bot_wait_ms", "fe_bot_shot_s", "fe_bot_hold_ms", "bot_power", "bot_pack", "bot_pack_hold", "race_pack_log", "bot_opponent_power", "bot_warp_gps", "bot_safehouse_s", "bot_no_catchup", "bot_nitrous", "bot_boost", "bot_crew", "bot_shortcuts", "bot_power_gear", "bot_power_gear_mul", "bot_max_upgrades", "bot_drift_win", "bot_qr_filter", "bot_qr_event", "census", "census_granule", "census_cache_bits", "census_report_s", "census_hud", "hud_probe", "delay_probe", "buffer_queue", "hud_side", "hud_ahead", "hud_ahead_strict",
    // Carbon effects through the port's programs (src/lib/winapi/d3dx9_fx.cpp).
    "carbon_shaders", "carbon_particles", "carbon_bones", "post_effects", "headlights", "sky_lean", "sky_solid", "solid_alpha_zero", "widescreen_fov", "debug_headlight", "ucap_technique", "carbon_sky", "carbon_fe", "debug_fog", "fog", "car_envmap", "car_specular", "car_light_transpose", "debug_car_cube", "debug_cube_stats", "console_lighting", "console_gamma", "road_lighting", "reflect_alpha", "reflect_fixed_power", "debug_tint", "gfx_detail", "debug_registry", "racing_resolution", "motion_blur", "shader_detail", "auto_input", "debug_carbon_colors", "screenshot_every", "screenshot_from", "screenshot_count", "screenshot_pairs", "debug_post_ab", "debug_post_bloom", "debug_post_ab_lut", "debug_post_lut", "debug_post_vignette", "debug_queue_watch", "debug_movies", "debug_shader_detail_at", "debug_resolution_at",
    // Sampling profiler (src/platform/sampler.cpp, from NFSUG2_VITA).
    "sampler", "sampler_interval_us", "sampler_thread", "sampler_copies",
    // Cores, logs and the benchmark.
    "use_core3", "core3_tasks", "timing_log", "core_probe", "timing_phases", "hitch_log", "hitch_probe_ms", "ref_log", "console_log",
    "benchmark", "benchmark_exit", "benchmark_seconds", "benchmark_laps", "benchmark_opponents", "benchmark_track",
    "benchmark_timing_log", "benchmark_mode", "benchmark_car", "benchmark_driver",
    // Renderer.
    "alpha_draw_order", "sky_draw_order", "flip_hold", "road_reflection_interval", "road_reflection", "debug_detail_force", "copy_alias", "debug_copy_alias_toggle", "debug_sort_toggle", "skip_unused_alpha_test", "matrices_on_render_thread", "texture_cache_mb", "texture_async",
    "gxm_precomputed", "gxm_lists", "gxm_core2", "gxm_program_list", "cull_swap", "debug_frame_dump", "debug_frame_dump_from",
    "debug_skip_cycle", "debug_skip_from", "debug_skip_frames", "debug_texlock_outside", "debug_bone_check", "debug_watch", "debug_find", "debug_scan", "find_dots", "debug_poke", "pool_log", "debug_texoffset", "debug_evict_buffers", "car_reflections", "debug_no_yield", "thread_normal", "scenery_scale", "fx_commit_light", "native_check", "native_math", "native_scenery", "native_scenery_check", "native_hud", "native_hud_check", "gxm_parameter_buffer_mb", "native_jdlz", "native_jdlz_check", "movie_rows_native", "movie_convert_unlocked", "texture_upload_unlocked", "fast_chunk_unload", "city_reserve", "file_log", "load_trace", "race_start_yield", "pump_yield", "drain_deferred_textures", "drain_deferred_vbs", "car_cache_trim", "pool_fill", "sim_hz", "sim_round", "hitch_ms", "sim_sync_inertia_pct", "audio_xa_native", "audio_xas_native", "frame_parts", "overlap_start", "display_priority", "render_priority", "render_lend", "debug_no_dmr", "debug_side_words", "lock_boost", "gpu_time", "blit_table", "debug_ab", "vt_padded_lut", "promote_lo", "promote_hi", "fe_log", "bank_unlocked", "debug_bank_skip", "ug2_layout",
    // Native versions of guest code and their shadow compares.
    "bank_native", "flare_quads", "world_detail_max", "gpu_reserve_borrow", "debug_gpu_squat_kb", "debug_phycont_squat_kb", "display_step", "flare_log", "shadow_bank", "audio_kernel_check", "audio_max_rate", "audio_hold", "list_boost", "upload_boost", "debug_slot_poll", "seek_unlocked", "lazy_open", "lazy_open_list", "mixer_probe", "mixer_split", "mixer_split_cores", "mixer_split_priority", "mixer_split_modes", "mixer_split_cycle", "mixer_split_us", "audio_late_sleep_us", "bot_crew_any", "bot_warp_event", "file_reopen_log_ms", "open_close_unlocked", "surface_lend", "debug_surface_level", "audio_hold_ab", "engine_audio_keep", "audio_paced_step", "audio_duty", "audio_unlocked", "audio_write_lead", "sound_service_unlocked", "sound_service_audio_priority", "audio_lock_free", "audio_thread_core", "movie_thread_core", "movie_split", "movies_mp4", "sampler_mark_section", "critsec_trace", "critsec_free_relock", "critsec_handoff", "d3d_queue_draw_primitive", "sampler_stack", "sampler_wait_stack", "sampler_frame_marks", "debug_buffer_copies", "quad_upload_extent", "envmap_interval", "envmap_unused", "timer_native", "fx_commit_cache", "fx_store_cache", "flush_offload", "display_thread", "display_core", "sound_thread", "sound_core", "sound_priority", "sleep_log", "flush_timing", "flush_probe", "d3d_defer", "flush_globals_probe", "flush_contexts", "present_queued", "debug_lock_callers", "defer_locks", "defer_stretch", "flush_check", "flush_wrapper_check", "load_fence", "region_plan_lock", "region_stress", "defer_bound_only", "flush_fence", "flush_view_copies", "flush_pose_copies", "game_gamma", "cpu_clock",
    "stream_track_kb", "stream_subpool_kb", "audio_pool_kb", "city_buffer_keep", "bot_sweep", "lock_boost_ab", "car_count_kb", "coll_native", "shadow_coll", "cull_native", "cull_parallel", "shadow_cull",
    "draw_native", "shadow_draw", "flush_native", "flush_async", "flush_async_core", "flush_async_priority",
    "flush_async_frame", "flares_native", "flares_parallel", "shadow_flares",
    "load_native", "shadow_load", "math_native", "shadow_math", "particles_native", "particles_update",
    "particles_parallel", "particles_direct", "shadow_particles", "prep_native", "shadow_prep",
};

bool isKnown(const char* key)
{
    for (const char* known : Known)
    {
        if (strcmp(known, key) == 0)
            return true;
    }
    return false;
}

struct Entry
{
    char key[MaxKey];
    char value[MaxValue];
};

Entry s_entries[MaxEntries];
int   s_count = 0;

const char* find(const char* key)
{
    for (int i = 0; i < s_count; ++i)
    {
        if (strcmp(s_entries[i].key, key) == 0)
            return s_entries[i].value;
    }
    return nullptr;
}

bool isSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Trims spaces and line ends in place; returns the trimmed start.
char* trim(char* text)
{
    while (isSpace(*text))
        text++;
    char* end = text + strlen(text);
    while (end > text && isSpace(end[-1]))
        *--end = 0;
    return text;
}

// Reads one line into line; false at the end of the file. A line longer than the buffer is consumed whole and
// returned as too long.
bool readLine(FILE* file, char* line, int size, bool* tooLong)
{
    if (!fgets(line, size, file))
        return false;
    *tooLong = false;
    if (!strchr(line, '\n') && !feof(file))
    {
        *tooLong = true;
        int c;
        while ((c = fgetc(file)) != EOF && c != '\n')
        {
        }
    }
    return true;
}

}

void Config::load(const char* path)
{
    s_count = 0;
    FILE* file = fopen(path, "rt");
    if (!file)
        return;
    char buffer[MaxLine];
    bool tooLong = false;
    for (int number = 1; readLine(file, buffer, sizeof(buffer), &tooLong); ++number)
    {
        char* line = buffer;
        if (number == 1 && strncmp(line,"\xef\xbb\xbf", 3) == 0)
            line += 3;
        if (tooLong)
        {
            logError("config line %d: longer than %d characters, ignored", number, MaxLine - 2);
            continue;
        }
        line = trim(line);
        if (!line[0] || line[0] == '#')
            continue;
        char* separator = strchr(line, '=');
        if (!separator)
        {
            logError("config line %d: no '=', ignored", number);
            continue;
        }
        *separator = 0;
        const char* key = trim(line);
        const char* value = trim(separator + 1);
        if (!key[0] || strlen(key) >= MaxKey || strlen(value) >= MaxValue)
        {
            logError("config line %d: empty key, key over %d or value over %d characters, ignored", number,
                     MaxKey - 1, MaxValue - 1);
            continue;
        }
        const bool known = isKnown(key);
        if (find(key))
        {
            if (known)
                logError("config line %d: %s repeated, first value kept", number, key);
            continue;
        }
        if (s_count == MaxEntries)
        {
            logError("config line %d: more than %d entries, %s ignored", number, MaxEntries, key);
            continue;
        }
        // Unknown keys are kept too, so that a repeat is not reported again; nothing reads them.
        Entry& entry = s_entries[s_count++];
        strcpy(entry.key, key);
        strcpy(entry.value, value);
        if (known)
            logInfo("config %s=%s", entry.key, entry.value);
        else
            logError("config: unknown setting '%s'", entry.key);
    }
    fclose(file);
}

bool Config::tryGetBool(const char* key, bool* value)
{
    const char* text = find(key);
    if (!text)
        return false;
    static const char* const On[] = { "on", "true", "yes", "1" };
    static const char* const Off[] = { "off", "false", "no", "0" };
    for (int i = 0; i < 4; ++i)
    {
        if (strcasecmp(text, On[i]) == 0 || strcasecmp(text, Off[i]) == 0)
        {
            *value = strcasecmp(text, On[i]) == 0;
            return true;
        }
    }
    logError("config %s=%s is not a boolean (on/off, true/false, yes/no, 1/0), ignored", key, text);
    return false;
}

bool Config::tryGetInt(const char* key, int* value)
{
    const char* text = find(key);
    if (!text)
        return false;
    char* end = nullptr;
    errno = 0;
    const long number = strtol(text, &end, 10);
    if (end == text || *end || errno == ERANGE || number < INT_MIN || number > INT_MAX)
    {
        logError("config %s=%s is not an integer, ignored", key, text);
        return false;
    }
    *value = int(number);
    return true;
}

bool Config::getBool(const char* key, bool defaultValue)
{
    bool value = defaultValue;
    return tryGetBool(key, &value) ? value : defaultValue;
}

int Config::getInt(const char* key, int defaultValue)
{
    int value = defaultValue;
    return tryGetInt(key, &value) ? value : defaultValue;
}

const char* Config::getString(const char* key, const char* defaultValue)
{
    const char* value = find(key);
    return value ? value : defaultValue;
}

int Config::getChoice(const char* key, const char* const* names, int count, int defaultIndex)
{
    const char* text = find(key);
    if (!text)
        return defaultIndex;
    for (int i = 0; i < count; ++i)
    {
        if (strcasecmp(text, names[i]) == 0)
            return i;
    }
    char list[MaxLine] = "";
    for (int i = 0; i < count; ++i)
    {
        if (i)
            strncat(list, "/", sizeof(list) - strlen(list) - 1);
        strncat(list, names[i], sizeof(list) - strlen(list) - 1);
    }
    logError("config %s=%s is not one of %s, %s used", key, text, list, names[defaultIndex]);
    return defaultIndex;
}

}
