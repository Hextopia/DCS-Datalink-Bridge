/*
 * dcs_efm_and_cockpit_c_api.h
 * Complete C11 / C++20 interface for:
 *   1. All 53 DCS External Flight Model (ed_fm_*) exports (37 documented + 16 undocumented)
 *   2. All 4 Native Avionics Module lifecycle (ed_module_*) exports
 *   3. All 51 CockpitBase.dll C-linkage (ed_cockpit_*) functions + runtime loader
 *
 * Target ABI: Windows x64 (__cdecl / Microsoft x64 calling convention).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define DCS_MOD_EXPORT __declspec(dllexport)
#else
#define DCS_MOD_EXPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. EFM DATA STRUCTURES (Standard + Undocumented Extensions)
 * ============================================================================ */

typedef struct EdDrawArgument {
    float f;
} EdDrawArgument;

/* Used by ed_fm_push_simulation_event / ed_fm_pop_simulation_event */
typedef struct ed_fm_simulation_event {
    unsigned int event_type;
    double       event_time;
    float        event_params[16];
    char         event_message[512];
} ed_fm_simulation_event;

/* Used by ed_fm_LERX_vortex_update */
typedef struct LERX_vortex_spline_point {
    float pos[3];
    float vel[3];
    float radius;
    float opacity;
} LERX_vortex_spline_point;

typedef struct LERX_vortex {
    float                     opacity;
    float                     explosion_start;
    LERX_vortex_spline_point* spline;
    unsigned int              spline_points_count;
    unsigned int              spline_point_size_in_bytes; /* sizeof(LERX_vortex_spline_point) == 32 */
} LERX_vortex;

/* Used by ed_fm_set_clouds_density */
typedef struct atmo_clouds_and_precipation {
    double density;
    double precipitation;
} atmo_clouds_and_precipation;

/* Used by ed_fm_wind_vector_field_update_request / ed_fm_wind_vector_field_done */
typedef struct wind_vector_field_component {
    double pos[3];  /* Input: world X, Y, Z coordinates (meters) */
    double wind[3]; /* Output filled by DCS: wind Vx, Vy, Vz (m/s) */
} wind_vector_field_component;

typedef struct wind_vector_field {
    wind_vector_field_component* field;
    unsigned int                 field_points_count;
    unsigned int                 field_point_size_in_bytes; /* sizeof(wind_vector_field_component) == 48 */
    unsigned int                 space;                     /* 0 = world space, 1 = aircraft body space */
} wind_vector_field;

/* ============================================================================
 * 2. NATIVE MODULE LIFECYCLE EXPORTS (entry.lua binaries = { "MyModule" })
 * ============================================================================ */

/*
 * Implement these in a native avionics DLL to register C++ cockpit::avDevice
 * and cockpit::ccIndicator subclasses via edCore.dll!getRegistry().
 */
DCS_MOD_EXPORT void  ed_module_initialize(void);
DCS_MOD_EXPORT void  ed_module_release(void);
DCS_MOD_EXPORT void* ed_module_get_interface(const char* interface_name);
DCS_MOD_EXPORT void  ed_on_mission_start(void);

/* ============================================================================
 * 3. COMPLETE EFM EXPORTS (37 Public + 16 Undocumented = 53 Total)
 * ============================================================================ */

/* Force & Moment Accumulation */
DCS_MOD_EXPORT void   ed_fm_add_local_force(double* x, double* y, double* z, double* pos_x, double* pos_y, double* pos_z);
DCS_MOD_EXPORT void   ed_fm_add_global_force(double* x, double* y, double* z, double* pos_x, double* pos_y, double* pos_z);
DCS_MOD_EXPORT bool   ed_fm_add_local_force_component(double* x, double* y, double* z, double* pos_x, double* pos_y, double* pos_z);
DCS_MOD_EXPORT bool   ed_fm_add_global_force_component(double* x, double* y, double* z, double* pos_x, double* pos_y, double* pos_z);
DCS_MOD_EXPORT void   ed_fm_add_local_moment(double* x, double* y, double* z);
DCS_MOD_EXPORT void   ed_fm_add_global_moment(double* x, double* y, double* z);
DCS_MOD_EXPORT bool   ed_fm_add_local_moment_component(double* x, double* y, double* z);
DCS_MOD_EXPORT bool   ed_fm_add_global_moment_component(double* x, double* y, double* z);

/* Simulation Step & State Input */
DCS_MOD_EXPORT void   ed_fm_simulate(double dt);
DCS_MOD_EXPORT void   ed_fm_set_surface(double h, double h_obj, unsigned surface_type, double normal_x, double normal_y, double normal_z);
DCS_MOD_EXPORT void   ed_fm_set_atmosphere(double h, double t, double a, double ro, double p, double wind_vx, double wind_vy, double wind_vz);
DCS_MOD_EXPORT void   ed_fm_set_current_mass_state(double mass, double center_of_mass_x, double center_of_mass_y, double center_of_mass_z, double moment_of_inertia_x, double moment_of_inertia_y, double moment_of_inertia_z);
DCS_MOD_EXPORT void   ed_fm_set_current_state(double ax, double ay, double az, double vx, double vy, double vz, double px, double py, double pz, double omegadotx, double omegadoty, double omegadotz, double omegax, double omegay, double omegaz, double quaternion_x, double quaternion_y, double quaternion_z, double quaternion_w);
DCS_MOD_EXPORT void   ed_fm_set_current_state_body_axis(double ax, double ay, double az, double vx, double vy, double vz, double wind_vx, double wind_vy, double wind_vz, double omegadotx, double omegadoty, double omegadotz, double omegax, double omegay, double omegaz, double yaw, double pitch, double roll, double common_angle_of_attack, double common_angle_of_slide);
DCS_MOD_EXPORT void   ed_fm_set_command(int command, float value);
DCS_MOD_EXPORT bool   ed_fm_change_mass(double* delta_mass, double* delta_mass_pos_x, double* delta_mass_pos_y, double* delta_mass_pos_z, double* delta_mass_moment_of_inertia_x, double* delta_mass_moment_of_inertia_y, double* delta_mass_moment_of_inertia_z);

/* Fuel, Lifecycle, Damage & Repair */
DCS_MOD_EXPORT void   ed_fm_set_internal_fuel(double fuel);
DCS_MOD_EXPORT double ed_fm_get_internal_fuel(void);
DCS_MOD_EXPORT void   ed_fm_set_external_fuel(int station, double fuel, double x, double y, double z);
DCS_MOD_EXPORT double ed_fm_get_external_fuel(void);
DCS_MOD_EXPORT void   ed_fm_refueling_add_fuel(double fuel);
DCS_MOD_EXPORT void   ed_fm_configure(const char* cfg_path);
DCS_MOD_EXPORT void   ed_fm_release(void);
DCS_MOD_EXPORT double ed_fm_get_param(unsigned param_enum);
DCS_MOD_EXPORT void   ed_fm_cold_start(void);
DCS_MOD_EXPORT void   ed_fm_hot_start(void);
DCS_MOD_EXPORT void   ed_fm_hot_start_in_air(void);
DCS_MOD_EXPORT double ed_fm_get_shake_amplitude(void);
DCS_MOD_EXPORT void   ed_fm_set_immortal(bool value);
DCS_MOD_EXPORT void   ed_fm_unlimited_fuel(bool value);
DCS_MOD_EXPORT void   ed_fm_set_easy_flight(bool value);
DCS_MOD_EXPORT void   ed_fm_on_planned_failure(const char* failure_name);
DCS_MOD_EXPORT void   ed_fm_on_damage(int element, double element_integrity_factor);
DCS_MOD_EXPORT void   ed_fm_repair(void);
DCS_MOD_EXPORT bool   ed_fm_need_to_be_repaired(void);
DCS_MOD_EXPORT void   ed_fm_suspension_feedback(int idx, const void* info);
DCS_MOD_EXPORT bool   ed_fm_enable_debug_info(void);
DCS_MOD_EXPORT size_t ed_fm_debug_watch(int level, char* buffer, size_t maxlen);

/* Draw Arguments (v1 Legacy + Undocumented Contiguous float* v2 & FC3 Cockpit Variants) */
DCS_MOD_EXPORT void   ed_fm_set_draw_args(EdDrawArgument* array, size_t size);
DCS_MOD_EXPORT void   ed_fm_set_draw_args_v2(float* array, size_t size);
DCS_MOD_EXPORT void   ed_fm_set_fc3_cockpit_draw_args(EdDrawArgument* array, size_t size);
DCS_MOD_EXPORT void   ed_fm_set_fc3_cockpit_draw_args_v2(float* array, size_t size);

/* Undocumented Atmosphere, Wind Field, LERX, Trim, Events, Properties & Restricted Hooks */
DCS_MOD_EXPORT void   ed_fm_set_plugin_data_install_path(const char* mod_root_path);
DCS_MOD_EXPORT void   ed_fm_set_clouds_density(const atmo_clouds_and_precipation* info);
DCS_MOD_EXPORT bool   ed_fm_wind_vector_field_update_request(wind_vector_field* in_out);
DCS_MOD_EXPORT void   ed_fm_wind_vector_field_done(void);
DCS_MOD_EXPORT int    ed_fm_LERX_vortex_update(unsigned idx, LERX_vortex* out);
DCS_MOD_EXPORT bool   ed_fm_make_balance(double* ax, double* ay, double* az, double* vx, double* vy, double* vz, double* omegadotx, double* omegadoty, double* omegadotz, double* omegax, double* omegay, double* omegaz, double* yaw, double* pitch, double* roll);
DCS_MOD_EXPORT bool   ed_fm_push_simulation_event(const ed_fm_simulation_event* in_event);
/* WARNING: DCS polls ed_fm_pop_simulation_event in a while(pop()) loop on the main thread!
 * Always pop/consume your event and return false when empty, or DCS.exe will freeze! */
DCS_MOD_EXPORT bool   ed_fm_pop_simulation_event(ed_fm_simulation_event* out_event);
DCS_MOD_EXPORT void   ed_fm_set_property_numeric(const char* property_name, float value);
DCS_MOD_EXPORT void   ed_fm_set_property_string(const char* property_name, const char* value);
DCS_MOD_EXPORT void   ed_fm_restricted_set_pointer_to_self(void* host_woLA_ptr);
DCS_MOD_EXPORT double ed_fm_restricted_payload_calculate_drag(int station, const void* payload_info);
DCS_MOD_EXPORT void   ed_fm_restricted_payload_feedback(int station, const void* payload_feedback);

/* ============================================================================
 * 4. ALL 50 CockpitBase.dll ed_cockpit_* C-API EXPORTS + RUNTIME LOADER
 * ============================================================================ */

typedef struct DcsCockpitCApi {
#ifdef _WIN32
    HMODULE module_handle;
#endif
    /* A. Cockpit Parameters (6) */
    void* (*get_parameter_handle)(const char* name);
    void  (*update_parameter_with_number)(void* handle, double value);
    /* CRITICAL: Use update_parameter_with_string (not Lua param:set) when writing numeric
     * strings like "1688" or "007" read by "%s" text_using_parameter elements! */
    void  (*update_parameter_with_string)(void* handle, const char* str);
    bool  (*parameter_value_to_number)(const void* handle, double* out_val, bool interpolated);
    bool  (*parameter_value_to_string)(const void* handle, char* buffer, unsigned int max_len);
    int   (*compare_parameters)(void* handle_a, void* handle_b);

    /* B. Device & Clickable Action Dispatch (6) */
    void  (*dispatch_action_to_device)(unsigned char dev_id, int command, float value);
    void  (*set_action_to_device)(unsigned char dev_id, int command, float value);
    void  (*dispatch_action_digital)(int command);
    void  (*set_action_digital)(int command);
    void  (*dispatch_action_analog)(int command, float value);
    void  (*set_action_analog)(int command, float value);

    /* C. Cockpit & External Draw Arguments (4) */
    float (*get_draw_argument)(int arg_index);
    void  (*set_draw_argument)(int arg_index, float value);
    float (*get_external_draw_argument)(int arg_index);
    void  (*set_external_draw_argument)(int arg_index, float value);

    /* D. Aircraft Self-State, Properties, Track & Lua State (10) */
    double     (*get_base_sensor_output)(int sensor_index);
    void       (*get_self_coordinates)(double* out_x, double* out_y, double* out_z);
    void       (*get_self_velocity)(double* out_vx, double* out_vy, double* out_vz);
    double     (*get_self_airspeed)(void);
    void*      (*aircraft_get_property)(const char* prop_name);
    bool       (*aircraft_try_get_property)(const char* prop_name, void* out_val);
    bool       (*track_is_reading)(void);
    bool       (*track_is_writing)(void);
    void*      (*open_lua_state)(const char* debug_name);
    void       (*close_lua_state)(void* lua_state);

    /* E. Internal & External Lighting (9) */
    bool  (*get_external_lights_power)(void);
    void  (*set_external_lights_power)(bool on);
    void* (*external_lights_get_reference)(const char* name);
    void* (*external_lights_get_child)(void* parent_ref, unsigned int child_idx);
    void* (*internal_lights_get_reference)(const char* name);
    void  (*internal_lights_get_reference_get_color)(void* light_ref, float* r, float* g, float* b, float* a);
    void  (*internal_lights_get_reference_set_color)(void* light_ref, float r, float g, float b, float a);
    void  (*internal_lights_get_reference_set_attenuation)(void* light_ref, float c0, float c1, float c2, float range);
    void  (*internal_lights_get_reference_set_cone)(void* light_ref, float inner_rad, float outer_rad);

    /* F. Integrated DCS VoIP & Crew Intercom (15) */
    void  (*voip_register_radio)(int radio_id, const char* name);
    void  (*voip_omit_radio_registration)(int radio_id);
    void  (*voip_add_receiver)(int radio_id, void* w_radio_receiver);
    void  (*voip_push_radio_name)(const char* name);
    void  (*voip_push_radio_name2)(int radio_id, const char* name);
    void  (*voip_enable_for_transmission)(int radio_id, bool enable);
    void  (*voip_enable_for_transmission2)(int radio_id, bool enable, int mode);
    void  (*voip_start_stop_transmission)(bool start);
    void  (*voip_start_stop_transmission2)(int radio_id, bool start);
    void  (*voip_enable_crew_comm)(bool enable);
    void  (*voip_enable_hot_mike)(bool enable);
    void  (*voip_start_stop_crew_comm_talk)(bool start);
    void  (*voip_override_crew_comm_volume)(float volume);
    void  (*voip_enable_bare_voice)(bool enable);
    void  (*voip_modify_crew_bare_voice_volume)(float volume);
} DcsCockpitCApi;

#ifdef _WIN32
static inline bool dcs_cockpit_c_api_load(DcsCockpitCApi* api) {
    if (!api) return false;
    HMODULE h = GetModuleHandleW(L"CockpitBase.dll");
    if (!h) return false;
    if (api->module_handle == h && api->get_parameter_handle != NULL) return true;
    api->module_handle = h;
#define DCS_LOAD_C_SYM(field) \
    *(FARPROC*)(&api->field) = GetProcAddress(h, "ed_cockpit_" #field)
    DCS_LOAD_C_SYM(get_parameter_handle);
    DCS_LOAD_C_SYM(update_parameter_with_number);
    DCS_LOAD_C_SYM(update_parameter_with_string);
    DCS_LOAD_C_SYM(parameter_value_to_number);
    DCS_LOAD_C_SYM(parameter_value_to_string);
    DCS_LOAD_C_SYM(compare_parameters);
    DCS_LOAD_C_SYM(dispatch_action_to_device);
    DCS_LOAD_C_SYM(set_action_to_device);
    DCS_LOAD_C_SYM(dispatch_action_digital);
    DCS_LOAD_C_SYM(set_action_digital);
    DCS_LOAD_C_SYM(dispatch_action_analog);
    DCS_LOAD_C_SYM(set_action_analog);
    DCS_LOAD_C_SYM(get_draw_argument);
    DCS_LOAD_C_SYM(set_draw_argument);
    DCS_LOAD_C_SYM(get_external_draw_argument);
    DCS_LOAD_C_SYM(set_external_draw_argument);
    DCS_LOAD_C_SYM(get_base_sensor_output);
    DCS_LOAD_C_SYM(get_self_coordinates);
    DCS_LOAD_C_SYM(get_self_velocity);
    DCS_LOAD_C_SYM(get_self_airspeed);
    DCS_LOAD_C_SYM(aircraft_get_property);
    DCS_LOAD_C_SYM(aircraft_try_get_property);
    DCS_LOAD_C_SYM(track_is_reading);
    DCS_LOAD_C_SYM(track_is_writing);
    DCS_LOAD_C_SYM(open_lua_state);
    DCS_LOAD_C_SYM(close_lua_state);
    DCS_LOAD_C_SYM(get_external_lights_power);
    DCS_LOAD_C_SYM(set_external_lights_power);
    DCS_LOAD_C_SYM(external_lights_get_reference);
    DCS_LOAD_C_SYM(external_lights_get_child);
    DCS_LOAD_C_SYM(internal_lights_get_reference);
    DCS_LOAD_C_SYM(internal_lights_get_reference_get_color);
    DCS_LOAD_C_SYM(internal_lights_get_reference_set_color);
    DCS_LOAD_C_SYM(internal_lights_get_reference_set_attenuation);
    DCS_LOAD_C_SYM(internal_lights_get_reference_set_cone);
    DCS_LOAD_C_SYM(voip_register_radio);
    DCS_LOAD_C_SYM(voip_omit_radio_registration);
    DCS_LOAD_C_SYM(voip_add_receiver);
    DCS_LOAD_C_SYM(voip_push_radio_name);
    DCS_LOAD_C_SYM(voip_push_radio_name2);
    DCS_LOAD_C_SYM(voip_enable_for_transmission);
    DCS_LOAD_C_SYM(voip_enable_for_transmission2);
    DCS_LOAD_C_SYM(voip_start_stop_transmission);
    DCS_LOAD_C_SYM(voip_start_stop_transmission2);
    DCS_LOAD_C_SYM(voip_enable_crew_comm);
    DCS_LOAD_C_SYM(voip_enable_hot_mike);
    DCS_LOAD_C_SYM(voip_start_stop_crew_comm_talk);
    DCS_LOAD_C_SYM(voip_override_crew_comm_volume);
    DCS_LOAD_C_SYM(voip_enable_bare_voice);
    DCS_LOAD_C_SYM(voip_modify_crew_bare_voice_volume);
#undef DCS_LOAD_C_SYM
    return api->get_parameter_handle != NULL;
}
#endif

#ifdef __cplusplus
}
#endif
