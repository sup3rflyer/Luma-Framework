#pragma once

#if DEVELOPMENT

#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

// Lightweight file-based Dev IPC bridge (strictly DEVELOPMENT + luma-snapshots.txt enabled):
// Lets tools/br_remote.py control the live Blue Reflection camera, feature toggles, hot shader reload,
// fast backbuffer / DXR AOV grabs, virtual gamepad stick sweeps, and full FrameSnapshot captures unattended.
namespace DevIPC
{
   inline std::filesystem::path ipc_dir;
   inline std::filesystem::path cmd_path;
   inline std::filesystem::path resp_path;
   inline std::filesystem::path resp_tmp_path;
   inline std::filesystem::path heartbeat_path;
   inline bool initialized = false;

   // Deferred multi-frame command state (for wait_frames, snapshot, pad_tap, and grab_burst)
   inline uint64_t pending_seq = 0;
   inline int pending_wait_frames = 0;
   inline bool pending_snapshot = false;
   inline bool pending_hud_dump = false;
   inline bool pending_event = false;
   inline int pending_tap_release_wait = 0;
   inline int pending_burst_total = 0;
   inline int pending_burst_idx = 0;
   inline std::filesystem::path pending_burst_dir;
   inline std::string pending_burst_aov;
   inline uint32_t present_counter = 0;
   inline std::chrono::steady_clock::time_point last_fps_tp = std::chrono::steady_clock::now();
   inline uint32_t last_fps_frames = 0;
   inline float smooth_fps = 0.f;

   inline void Init()
   {
      if (initialized) return;
      initialized = true;
      if (FrameSnapshot::root.empty()) return;
      std::error_code ec;
      const std::filesystem::path preferred = L"H:\\scratch\\blue-reflection\\ipc";
      if (std::filesystem::exists(L"H:\\scratch", ec)) ipc_dir = preferred;
      else ipc_dir = std::filesystem::temp_directory_path(ec) / "luma-blue-reflection" / "ipc";
      std::filesystem::create_directories(ipc_dir, ec);
      cmd_path = ipc_dir / "cmd.txt";
      resp_path = ipc_dir / "resp.json";
      resp_tmp_path = ipc_dir / "resp.tmp";
      heartbeat_path = ipc_dir / "heartbeat.json";
      // Clear stale commands from previous runs
      std::filesystem::remove(cmd_path, ec);
   }

   inline std::string JsonEscape(const std::string& s)
   {
      std::string out;
      out.reserve(s.size() + 8);
      for (char c : s)
      {
         if (c == '\\') out += "\\\\";
         else if (c == '"') out += "\\\"";
         else if (c == '\n') out += "\\n";
         else if (c == '\r') {}
         else out += c;
      }
      return out;
   }

   inline void WriteAtomic(const std::filesystem::path& dst, const std::string& content)
   {
      std::error_code ec;
      const auto tmp = dst.parent_path() / (dst.filename().string() + ".tmp");
      {
         std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
         if (!out) return;
         out.write(content.data(), content.size());
      }
      // Fails while the other side has the file open for reading
      for (int attempt = 0; attempt < 5 && !MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING); attempt++) Sleep(1);
   }

   inline std::string BuildStatusJson(uint64_t seq, bool ok, const std::string& msg, const DeviceData& device_data, const DXRPasses::DeviceState& dxr_state)
   {
      auto& cs = CameraTools::Get();
      float ge[3], gl[3], fe[3], pp[3] = {}, fyaw, fpitch, extra_elev, extra_yaw;
      bool has_cam = false;
      {
         const std::lock_guard lock(cs.mutex);
         has_cam = cs.has_game_cam;
         std::memcpy(ge, cs.game_eye, 12);
         std::memcpy(gl, cs.game_look, 12);
         std::memcpy(fe, cs.free_eye, 12);
         fyaw = cs.free_yaw;
         fpitch = cs.free_pitch;
         extra_elev = cs.orbit.extra_elev_rad;
         extra_yaw = cs.orbit.extra_yaw_rad;
      }
      const auto& sc = DXRPasses::GlobalScene();
      const CutsceneFocus::TelemetrySnapshot cutscene_dof = CutsceneFocus::GetTelemetry();
      std::ostringstream js;
      js << std::fixed << std::setprecision(4)
         << "{\n"
         << "  \"seq\": " << seq << ",\n"
         << "  \"ok\": " << (ok ? "true" : "false") << ",\n"
         << "  \"message\": \"" << JsonEscape(msg) << "\",\n"
         << "  \"pid\": " << GetCurrentProcessId() << ",\n"
         << "  \"frame\": " << cb_luma_global_settings.FrameIndex << ",\n"
         << "  \"fps\": " << smooth_fps << ",\n"
         << "  \"resolution\": [" << int(device_data.output_resolution.x) << ", " << int(device_data.output_resolution.y) << "],\n"
         << "  \"upscale\": { \"mode\": \"" << RenderScale::names[RenderScale::active.load()] << "\", \"scene\": [" << RenderScale::render_width.load() << ", " << RenderScale::render_height.load() << "], \"sr_type\": " << int(device_data.sr_type)
         << ", \"substituted\": " << RenderScale::substituted.load() << ", \"depth_binds\": " << RenderScale::depth_binds.load() << ", \"depth_fills\": " << RenderScale::depth_fills.load() << ", \"lit_draws\": " << RenderScale::lit_draws.load() << ", \"lit_reads\": " << RenderScale::lit_reads.load() << ", \"sr_frames\": " << DLAA::frames.load() << " },\n"
         << "  \"frame_generation\": { \"mode\": " << int(FrameGeneration::mode.load()) << ", \"chosen\": " << FrameGeneration::chosen << ", \"backend\": \"" << FrameGeneration::GetBackendShortName(FrameGeneration::active_backend.load()) << "\", \"provider\": \"" << JsonEscape(FrameGeneration::GetActiveProviderName())
         << "\", \"avail\": { \"dlss\": " << (FrameGeneration::IsBackendAvailable(FrameGeneration::UserBackend::DLSS) ? "true" : "false")
         << ", \"fsr_dx12\": " << (FrameGeneration::fsr_dx12_supported.load() && !FrameGeneration::fsr_dx12_failed.load() ? "true" : "false")
         << ", \"xess\": " << (FrameGeneration::IsBackendAvailable(FrameGeneration::UserBackend::XeSS) ? "true" : "false")
         << " }, \"display_hz\": " << FrameGeneration::refresh_rate.load() << ", \"late_share\": " << FrameGeneration::late_share.load() << ", \"frames\": " << FrameGeneration::frames.load() << ", \"generated\": " << FrameGeneration::generated.load() << ", \"resets\": " << FrameGeneration::resets.load()
         << ", \"failures\": " << FrameGeneration::failures.load() << ", \"clean\": " << FrameGeneration::clean_copies.load() << ", \"whole\": " << FrameGeneration::whole_copies.load() << ", \"cost_ms\": " << FrameGeneration::cost_ms.load() << ", \"dump\": " << FrameGeneration::dump_step.load() << " },\n"
         << "  \"camera\": {\n"
         << "    \"active\": " << (CameraTools::cam_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"pad_hook_ok\": " << (CameraTools::pad_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"costume_pitch_hook_ok\": " << (CameraTools::costume_pitch_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"event_check_ok\": " << (CameraTools::event_check_ok.load() ? "true" : "false") << ",\n"
         << "    \"in_cutscene\": " << (CameraTools::in_cutscene_last.load() ? "true" : "false") << ",\n"
         << "    \"in_costume_preview\": " << (CameraTools::in_costume_preview.load() ? "true" : "false") << ",\n"
         << "    \"block_game_controller\": " << (CameraTools::block_game_controller.load() ? "true" : "false") << ",\n"
         << "    \"has_game_cam\": " << (has_cam ? "true" : "false") << ",\n"
         << "    \"eye\": [" << ge[0] << ", " << ge[1] << ", " << ge[2] << "],\n"
         << "    \"look\": [" << gl[0] << ", " << gl[1] << ", " << gl[2] << "],\n"
         << "    \"has_player_pos\": " << (CameraTools::GetPlayerPos(pp) ? "true" : "false") << ",\n"
         << "    \"player_pos\": [" << pp[0] << ", " << pp[1] << ", " << pp[2] << "],\n"
         << "    \"free_cam\": " << (CameraTools::free_cam ? "true" : "false") << ",\n"
         << "    \"free_eye\": [" << fe[0] << ", " << fe[1] << ", " << fe[2] << "],\n"
         << "    \"free_yaw\": " << fyaw << ", \"free_pitch\": " << fpitch << ",\n"
         << "    \"unlock_low_angles\": " << (CameraTools::unlock_low_angles ? "true" : "false") << ",\n"
         << "    \"restore_dressing_room_tilt\": " << (CameraTools::restore_dressing_room_tilt ? "true" : "false") << ",\n"
         << "    \"cutscene_wiggle\": " << (CameraTools::cutscene_wiggle ? "true" : "false") << ",\n"
         << "    \"smooth_follow\": " << (CameraTools::smooth_follow ? "true" : "false") << ",\n"
         << "    \"smooth_follow_strength\": " << CameraTools::smooth_follow_strength << ",\n"
         << "    \"dxr_collision\": " << (CameraTools::dxr_collision ? "true" : "false") << ",\n"
         << "    \"extra_elev_rad\": " << extra_elev << ",\n"
         << "    \"extra_yaw_rad\": " << extra_yaw << ",\n"
         << "    \"zoom_scale\": " << CameraTools::zoom_scale << ",\n"
         << "    \"fov_offset_deg\": " << CameraTools::fov_offset_deg << "\n"
         << "  },\n"
         << "  \"virtual_pad\": {\n"
         << "    \"hooked\": " << (VirtualPad::IsHooked() ? "true" : "false") << ",\n"
         << "    \"di_hooked\": " << (VirtualPad::IsDIHooked() ? "true" : "false") << ",\n"
         << "    \"active\": " << (VirtualPad::IsActive() ? "true" : "false") << ",\n"
         << "    \"di_kbd_calls\": " << VirtualPad::GetDIKbdCalls() << ",\n"
         << "    \"xinput_calls\": " << VirtualPad::GetXInputCalls() << "\n"
         << "  },\n"
         << "  \"dxr\": {\n"
         << "    \"ready\": " << (DXRPasses::IsReady(dxr_state) ? "true" : "false") << ",\n"
         << "    \"rt_shadows\": " << (DXRPasses::rt_shadows ? "true" : "false") << ",\n"
         << "    \"rt_gi\": " << (DXRPasses::rt_gi ? "true" : "false") << ",\n"
         << "    \"chara_env_blend\": " << (DXRPasses::chara_env_blend ? "true" : "false") << ",\n"
         << "    \"tame_character_rim\": " << (CharacterShading::tame_character_rim ? "true" : "false") << ",\n"
         << "    \"rt_reflections\": " << (DXRPasses::rt_reflections ? "true" : "false") << ",\n"
         << "    \"split_screen_ab\": " << (DXRPasses::split_screen_ab ? "true" : "false") << ",\n"
         << "    \"sun_softness\": " << DXRPasses::sun_softness << ",\n"
         << "    \"gi_strength\": " << DXRPasses::gi_strength << ",\n"
         << "    \"refl_strength\": " << DXRPasses::refl_strength << ",\n"
         << "    \"valid_shadows\": " << (dxr_state.valid_shadows.load() ? "true" : "false") << ",\n"
         << "    \"valid_gi\": " << (dxr_state.valid_gi.load() ? "true" : "false") << ",\n"
         << "    \"valid_refl\": " << (dxr_state.valid_refl.load() ? "true" : "false") << ",\n"
         << "    \"static_blas\": " << sc.stat_static_blas.load() << ",\n"
         << "    \"missing_blas\": " << sc.stat_missing_blas.load() << ",\n"
         << "    \"tlas_instances\": " << sc.stat_tlas_instances.load() << ",\n"
         << "    \"cutout_tex\": " << sc.stat_cutout_tex.load() << ",\n"
         << "    \"cutout_inst\": " << sc.stat_cutout_inst.load() << ",\n"
         << "    \"skin_verts\": " << sc.stat_skin_verts.load() << ",\n"
         << "    \"hair_verts\": " << sc.stat_hair_verts.load() << ",\n"
         << "    \"so_overflows\": " << dxr_state.stat_so_overflows.load() << ",\n"
         << "    \"cull_hook_ok\": " << (CullingFix::cull_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"occluder_patch_ok\": " << (CullingFix::occluder_patch_ok.load() ? "true" : "false") << ",\n"
         << "    \"disable_software_occluder\": " << (CullingFix::disable_software_occluder ? "true" : "false") << ",\n"
         << "    \"rail_hooks_ok\": " << (CullingFix::rail_hooks_ok.load() ? "true" : "false") << ",\n"
         << "    \"clip_fade_hooks_ok\": " << (CullingFix::clip_fade_hooks_ok.load() ? "true" : "false") << ",\n"
         << "    \"clip_fade_skips\": " << CullingFix::stat_clip_fade_skips.load() << ",\n"
         << "    \"gbuf_fade_patched\": " << Shadows::gbuf_fade_patched.load() << ",\n"
         << "    \"cull_keep_radius_m\": " << CullingFix::keep_radius_m << ",\n"
         << "    \"cull_kept_objects\": " << CullingFix::stat_kept_last_frame.load() << ",\n"
         << "    \"rail_wall_restores\": " << CullingFix::stat_rail_restores.load() << "\n"
         << "  },\n"
         << "  \"cutscene_dof\": {\n"
         << "    \"enabled\": " << (CutsceneFocus::enabled ? "true" : "false") << ",\n"
         << "    \"strength\": " << CutsceneFocus::strength << ",\n"
         << "    \"fix_4k_dof_scale\": " << (CutsceneFocus::fix_4k_dof_scale ? "true" : "false") << ",\n"
         << "    \"in_event\": " << (cutscene_dof.in_event ? "true" : "false") << ",\n"
         << "    \"event_id\": " << cutscene_dof.event_id << ",\n"
         << "    \"event_name\": \"" << JsonEscape(cutscene_dof.event_name) << "\",\n"
         << "    \"sequence_id\": " << cutscene_dof.sequence_id << ",\n"
         << "    \"shot_index\": " << cutscene_dof.shot_index << ",\n"
         << "    \"dialogue_line\": " << cutscene_dof.dialogue_line << ",\n"
         << "    \"speaker_id\": " << cutscene_dof.speaker_id << ",\n"
         << "    \"focus_id\": " << cutscene_dof.focus_id << ",\n"
         << "    \"is_graded\": " << (cutscene_dof.is_graded ? "true" : "false") << ",\n"
         << "    \"script_aperture\": " << cutscene_dof.script_aperture << ",\n"
         << "    \"native_L\": " << cutscene_dof.native_L << ",\n"
         << "    \"native_aperture\": " << cutscene_dof.native_aperture << ",\n"
         << "    \"fov_deg\": " << cutscene_dof.fov_deg << ",\n"
         << "    \"applied_L\": " << cutscene_dof.applied_L << ",\n"
         << "    \"applied_aperture\": " << cutscene_dof.applied_aperture << ",\n"
         << "    \"focus_source\": \"" << cutscene_dof.focus_source << "\",\n"
         << "    \"racks_in_shot\": " << cutscene_dof.racks_in_shot << ",\n"
         << "    \"lut_hook_ok\": " << (cutscene_dof.lut_hook_ok ? "true" : "false") << ",\n"
         << "    \"event_hook_ok\": " << (cutscene_dof.event_hook_ok ? "true" : "false") << ",\n"
         << "    \"cut_count\": " << cutscene_dof.cut_count << ",\n"
         << "    \"char_count\": " << cutscene_dof.char_count << ",\n"
         << "    \"override_count\": " << cutscene_dof.override_count << ",\n"
         << "    \"override_errors\": " << cutscene_dof.override_errors << ",\n"
         << "    \"cam_eye\": [" << cutscene_dof.cam_eye[0] << ", " << cutscene_dof.cam_eye[1] << ", " << cutscene_dof.cam_eye[2] << "],\n"
         << "    \"cam_look\": [" << cutscene_dof.cam_look[0] << ", " << cutscene_dof.cam_look[1] << ", " << cutscene_dof.cam_look[2] << "],\n"
         << "    \"chars\": [";
      for (size_t ci = 0; ci < cutscene_dof.onscreen_chars.size(); ci++)
      {
         const auto& c = cutscene_dof.onscreen_chars[ci];
         if (ci > 0) js << ", ";
         js << "{\"id\":" << c.id << ",\"x\":" << c.x << ",\"y\":" << c.y << ",\"depth\":" << c.depth << ",\"blur\":" << c.blur_px << "}";
      }
      js << "]\n"
         << "  },\n"
         << "  \"event_launcher\": " << EventLauncher::GetStatusJson() << ",\n"
         << "  \"vfx_lights\": {\n"
         << "    \"enabled\": " << (VfxLights::enabled ? "true" : "false") << ",\n"
         << "    \"strength\": " << VfxLights::strength << ",\n"
         << "    \"status\": \"" << VfxLights::GetStatusName() << "\",\n"
         << "    \"orig_light_count\": " << VfxLights::orig_light_count.load() << ",\n"
         << "    \"injected_light_count\": " << VfxLights::injected_light_count.load() << ",\n"
         << "    \"active_effect_lights\": " << VfxLights::active_effect_lights.load() << ",\n"
         << "    \"active_emissive_lights\": " << VfxLights::active_emissive_lights.load() << ",\n"
         << "    \"clc_t0_bytes\": " << VfxLights::clc_t0_bytes.load() << ",\n"
         << "    \"clc_u0_bytes\": " << VfxLights::clc_u0_bytes.load() << ",\n"
         << "    \"clc_t0_matches_lighting\": " << (VfxLights::clc_t0_matches_lighting.load() ? "true" : "false") << ",\n"
         << "    \"clc_injected_draws\": " << VfxLights::clc_injected_draws.load() << ",\n"
         << "    \"vfx_patched_shaders\": " << VfxLights::vfx_patched_shaders.load() << ",\n"
         << "    \"vfx_failed_shaders\": " << VfxLights::vfx_failed_shaders.load() << ",\n"
         << "    \"lighting_shaders\": " << VfxLights::lighting_shaders.load() << ",\n"
         << "    \"vfx_draws_last_frame\": " << VfxLights::vfx_draws_last_frame.load() << ",\n"
         << "    \"captures\": " << VfxLights::captures.load() << ",\n"
         << "    \"soft_particles\": " << (VfxLights::soft_particles ? "true" : "false") << ",\n"
         << "    \"soft_particle_strength\": " << VfxLights::soft_particle_strength << ",\n"
         << "    \"soft_particle_char_cm\": " << VfxLights::soft_particle_char_cm << ",\n"
         << "    \"soft_particle_scene_cm\": " << VfxLights::soft_particle_scene_cm << ",\n"
         << "    \"soft_particle_patched\": " << VfxLights::soft_particle_patched.load() << ",\n"
         << "    \"soft_particle_draws\": " << VfxLights::soft_particle_draws.load() << ",\n"
         << "    \"soft_particle_mesh_skipped\": " << VfxLights::soft_particle_mesh_skipped.load() << ",\n"
         << "    \"soft_particle_state_skipped\": " << VfxLights::soft_particle_state_skipped.load() << "\n"
         << "  },\n"
         << "  \"toggles\": {\n"
         << "    \"hide_hud\": " << (DebugTools::hide_hud ? "true" : "false") << ",\n"
         << "    \"fix_school_map_hud\": " << (DebugTools::fix_school_map_hud ? "true" : "false") << ",\n"
         << "    \"skipped_overlap_hud_draws\": " << DebugTools::skipped_overlap_hud_draws.load() << ",\n"
         << "    \"dlaa\": " << (DLAA::enabled ? "true" : "false") << ",\n"
         << "    \"dlss_preset\": " << dlss_render_preset << ",\n"
         << "    \"shadows\": " << (Shadows::enabled ? "true" : "false") << ",\n"
         << "    \"shadow_c0_texel\": " << Shadows::diag_c0_texel.load() << ",\n"
         << "    \"shadow_near_zoom\": " << Shadows::diag_near_zoom.load() << ",\n"
         << "    \"shadow_focus_dist\": " << Shadows::diag_focus_dist.load() << ",\n"
         << "    \"shadow_near_maps\": " << Shadows::near_maps.load() << ",\n"
         << "    \"ao\": " << (AmbientOcclusion::enabled ? "true" : "false") << ",\n"
         << "    \"contact_shadows\": " << (AmbientOcclusion::contact_shadows ? "true" : "false") << ",\n"
         << "    \"volumetric_fog\": " << (VolumetricFog::enabled ? "true" : "false") << ",\n"
         << "    \"vol_fog_draws\": " << VolumetricFog::draws.load() << ",\n"
         << "    \"vol_fog_marched\": " << VolumetricFog::marched_frames.load() << ",\n"
         << "    \"upgrade_reflections\": " << (PostUpgrades::upgrade_reflections ? "true" : "false") << ",\n"
         << "    \"upgrade_water\": " << (PostUpgrades::upgrade_water ? "true" : "false") << ",\n"
         << "    \"always_animate_water\": " << (PostUpgrades::always_animate_water ? "true" : "false") << ",\n"
         << "    \"water_draws\": " << PostUpgrades::water_draws.load() << ",\n"
         << "    \"water_fwd_river\": " << PostUpgrades::water_fwd_river_draws.load() << ",\n"
         << "    \"water_cwater\": " << PostUpgrades::water_cwater_draws.load() << ",\n"
         << "    \"water_swater\": " << PostUpgrades::water_swater_draws.load() << ",\n"
         << "    \"water_unfrozen\": " << PostUpgrades::water_unfrozen_draws.load() << ",\n"
         << "    \"full_res_freeze_frames\": " << (FreezeFrame::enabled ? "true" : "false") << ",\n"
         << "    \"freeze_captures\": " << FreezeFrame::captures.load() << ",\n"
         << "    \"freeze_substitutions\": " << FreezeFrame::substitutions.load() << "\n"
         << "  },\n"
         << "  \"qol\": {\n"
         << "    \"move_hook_ok\": " << (QoLTools::move_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"foot_slide_hook_ok\": " << (QoLTools::foot_slide_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"fix_foot_slide\": " << (QoLTools::fix_foot_slide ? "true" : "false") << ",\n"
         << "    \"live_move_motion_id\": " << QoLTools::live_move_motion_id.load() << ",\n"
         << "    \"live_move_speed_cm_s\": " << QoLTools::live_move_speed_cm_s.load() << ",\n"
         << "    \"live_anim_rate\": " << QoLTools::live_anim_rate.load() << ",\n"
         << "    \"live_vanilla_anim_rate\": " << QoLTools::live_vanilla_anim_rate.load() << ",\n"
         << "    \"autoplay_hook_ok\": " << (QoLTools::autoplay_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"movie_hook_ok\": " << (QoLTools::movie_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"sprint_enabled\": " << (QoLTools::sprint_enabled ? "true" : "false") << ",\n"
         << "    \"sprint_multiplier\": " << QoLTools::sprint_multiplier << ",\n"
         << "    \"live_sprinting\": " << (QoLTools::live_sprinting.load() ? "true" : "false") << ",\n"
         << "    \"live_sprint_scale\": " << QoLTools::live_sprint_scale.load() << ",\n"
         << "    \"move_hits\": " << QoLTools::move_hits.load() << ",\n"
         << "    \"smooth_360_movement\": " << (QoLTools::smooth_360_movement ? "true" : "false") << ",\n"
         << "    \"cutscene_autoplay\": " << (QoLTools::cutscene_autoplay ? "true" : "false") << ",\n"
         << "    \"autoplay_indicator\": " << (QoLTools::autoplay_indicator ? "true" : "false") << ",\n"
         << "    \"autoplay_visible\": " << (QoLTools::GetAutoplayHudState(DebugTools::hide_hud).visible ? "true" : "false") << ",\n"
         << "    \"autoplay_delay_sec\": " << QoLTools::autoplay_delay_sec << ",\n"
         << "    \"autoplay_voice\": " << (QoLTools::Get().hud_voice_playing.load() ? "true" : "false") << ",\n"
         << "    \"autoplay_progress\": " << QoLTools::Get().hud_progress.load() << ",\n"
         << "    \"autoplay_advances\": " << QoLTools::autoplay_advances.load() << ",\n"
         << "    \"live_in_choice\": " << (QoLTools::live_in_choice.load() ? "true" : "false") << ",\n"
         << "    \"choice_source_rva\": " << QoLTools::live_choice_source_rva.load() << ",\n"
         << "    \"last_balloon_caller_rva\": " << QoLTools::live_last_balloon_caller_rva.load() << ",\n"
         << "    \"battle_speed_enabled\": " << (QoLTools::battle_speed_enabled ? "true" : "false") << ",\n"
         << "    \"battle_speed_scale\": " << QoLTools::battle_speed_scale << ",\n"
         << "    \"battle_speed_indicator\": " << (QoLTools::battle_speed_indicator ? "true" : "false") << ",\n"
         << "    \"battle_speed_hud_visible\": " << (QoLTools::live_battle_speed_hud_visible.load() ? "true" : "false") << ",\n"
         << "    \"live_in_battle\": " << (QoLTools::live_in_battle.load() ? "true" : "false") << ",\n"
         << "    \"live_battle_speed_pct\": " << QoLTools::live_battle_speed_pct.load() << ",\n"
         << "    \"extended_draw_distance\": " << (QoLTools::extended_draw_distance ? "true" : "false") << ",\n"
         << "    \"draw_distance_scale\": " << QoLTools::draw_distance_scale << ",\n"
         << "    \"live_draw_distance_extended\": " << (QoLTools::live_draw_distance_extended.load() ? "true" : "false") << ",\n"
         << "    \"skip_startup_logos\": " << (QoLTools::skip_startup_logos ? "true" : "false") << ",\n"
         << "    \"logo_hook_ok\": " << (QoLTools::logo_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"logo_skips\": " << QoLTools::logo_skips.load() << ",\n"
         << "    \"mute_in_background\": " << (QoLTools::mute_in_background ? "true" : "false") << ",\n"
         << "    \"live_background_muted\": " << (QoLTools::live_background_muted.load() ? "true" : "false") << ",\n"
         << "    \"auto_hide_cursor\": " << (WindowFix::auto_hide_cursor ? "true" : "false") << ",\n"
         << "    \"cursor_hidden\": " << (WindowFix::cursor_hidden.load() ? "true" : "false") << ",\n"
         << "    \"skip_fmv\": " << (QoLTools::skip_fmv ? "true" : "false") << ",\n"
         << "    \"fmv_skips\": " << QoLTools::fmv_skips.load() << "\n"
         << "  },\n"
         << "  \"controller_prompts\": {\n"
         << "    \"mode\": " << int(ControllerPrompts::mode) << ",\n"
         << "    \"detected\": " << ControllerPrompts::detected_family.load() << ",\n"
         << "    \"matched_textures\": " << ControllerPrompts::matched_textures.load() << ",\n"
         << "    \"matched_icons\": " << std::popcount(ControllerPrompts::matched_icons.load()) << ",\n"
         << "    \"swapped_draws\": " << ControllerPrompts::swapped_draws.load() << "\n"
         << "  },\n"
         << "  \"battle_depth\": {\n"
         << "    \"enabled\": " << (DepthPrecision::enabled ? "true" : "false") << ",\n"
         << "    \"hook_ok\": " << (DepthPrecision::hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"in_battle\": " << (DepthPrecision::InBattle() ? "true" : "false") << ",\n"
         << "    \"near_cm\": " << DepthPrecision::stat_near.load() << ",\n"
         << "    \"far_m\": " << (DepthPrecision::stat_far.load() / 100.f) << ",\n"
         << "    \"nearest_cm\": " << DepthPrecision::stat_nearest.load() << ",\n"
         << "    \"raises\": " << DepthPrecision::stat_raises.load() << ",\n"
         << "    \"drops\": " << DepthPrecision::stat_drops.load() << ",\n"
         << "    \"cuts\": " << DepthPrecision::stat_cuts.load() << "\n"
         << "  },\n"
         << "  \"hair_material_fix\": {\n"
         << "    \"enabled\": " << (HairMaterialFix::enabled ? "true" : "false") << ",\n"
         << "    \"hook_ok\": " << (HairMaterialFix::hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"models_seen\": " << HairMaterialFix::models_seen.load() << ",\n"
         << "    \"tufts_fixed\": " << HairMaterialFix::tufts_fixed.load() << "\n"
         << "  },\n"
         << "  \"cloth_fix\": {\n"
         << "    \"enabled\": " << (ClothFix::enabled ? "true" : "false") << ",\n"
         << "    \"status\": \"" << JsonEscape(ClothFix::Get().status) << "\",\n"
         << "    \"verlet_cap_ok\": " << (ClothFix::verlet_cap_ok.load() ? "true" : "false") << ",\n"
         << "    \"prep_frame_ok\": " << (ClothFix::prep_frame_ok.load() ? "true" : "false") << ",\n"
         << "    \"swing_hooks_ok\": " << (ClothFix::swing_hooks_ok.load() ? "true" : "false") << ",\n"
         << "    \"wind_hooks_ok\": " << (ClothFix::wind_hooks_ok.load() ? "true" : "false") << ",\n"
         << "    \"prep_calls\": " << ClothFix::prep_calls.load() << ",\n"
         << "    \"prep_deferred\": " << ClothFix::prep_deferred.load() << ",\n"
         << "    \"prep_scaled\": " << ClothFix::prep_scaled.load() << ",\n"
         << "    \"swing_mode8_calls\": " << ClothFix::swing_mode8_calls.load() << ",\n"
         << "    \"swing_mode7_calls\": " << ClothFix::swing_mode7_calls.load() << ",\n"
         << "    \"swing_mode9_calls\": " << ClothFix::swing_mode9_calls.load() << ",\n"
         << "    \"swing_substeps\": " << ClothFix::swing_substeps.load() << ",\n"
         << "    \"wind_ticks_fixed\": " << ClothFix::wind_ticks_fixed.load() << ",\n"
         << "    \"last_cloth_dt_ms\": " << (std::isfinite(ClothFix::last_cloth_dt_ms.load()) ? ClothFix::last_cloth_dt_ms.load() : 0.f) << ",\n"
         << "    \"last_swing_dt_ms\": " << (std::isfinite(ClothFix::last_swing_dt_ms.load()) ? ClothFix::last_swing_dt_ms.load() : 0.f) << ",\n"
         << "    \"tracked_cloth_count\": " << ClothFix::tracked_cloth_count.load() << "\n"
         << "  },\n"
         << "  \"fast_load\": {\n"
         << "    \"enabled\": " << (FastLoad::enabled ? "true" : "false") << ",\n"
         << "    \"parallel_hook_ok\": " << (FastLoad::parallel_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"xor_hook_ok\": " << (FastLoad::xor_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"archives_total\": " << FastLoad::archives_total.load() << ",\n"
         << "    \"archives_parallel\": " << FastLoad::archives_parallel.load() << ",\n"
         << "    \"archive_mb\": " << (FastLoad::archive_bytes.load() / 1000000ull) << ",\n"
         << "    \"xor_skips\": " << FastLoad::xor_skips.load() << ",\n"
         << "    \"last_workers\": " << FastLoad::last_workers.load() << ",\n"
         << "    \"timed_archives\": " << FastLoad::timed_archives.load() << ",\n"
         << "    \"timed_ms\": " << (FastLoad::timed_us.load() / 1000ull) << ",\n"
         << "    \"last_ms\": " << FastLoad::last_ms.load() << ",\n"
         << "    \"slowest_ms\": " << FastLoad::slowest_ms.load() << "\n"
         << "  },\n"
         << "  \"vector_fonts\": {\n"
         << "    \"text_resolution\": " << (VectorFonts::text_resolution_enabled ? "true" : "false") << ",\n"
         << "    \"exact_glyphs\": " << (VectorFonts::exact_glyphs_enabled ? "true" : "false") << ",\n"
         << "    \"phase1_ok\": " << (VectorFonts::phase1_ok.load() ? "true" : "false") << ",\n"
         << "    \"phase2_ok\": " << (VectorFonts::phase2_ok.load() ? "true" : "false") << ",\n"
         << "    \"output_scale\": " << VectorFonts::output_scale.load() << ",\n"
         << "    \"tracked_textures\": " << VectorFonts::tracked_textures.load() << ",\n"
         << "    \"native_fallbacks\": " << VectorFonts::native_fallbacks.load() << ",\n"
         << "    \"total_vram_mb\": " << VectorFonts::TotalVramMB() << ",\n"
         << "    \"scaled_passes_count\": " << VectorFonts::scaled_passes_count.load() << ",\n"
         << "    \"scaled_icons_count\": " << VectorFonts::scaled_icons_count.load() << ",\n"
         << "    \"exact_glyphs_count\": " << VectorFonts::exact_glyphs_count.load() << ",\n"
         << "    \"exact_rejects\": \"" << VectorFonts::ExactRejects() << "\",\n"
         << "    \"line_squashed\": " << VectorFonts::line_squashed.load() << ",\n"
         << "    \"line_faded\": " << VectorFonts::line_faded.load() << ",\n"
         << "    \"line_min_scale_x\": " << VectorFonts::line_min_scale_x.load() << ",\n"
         << "    \"outline_fix_enabled\": " << (VectorFonts::outline_fix_enabled ? "true" : "false") << ",\n"
         << "    \"outline_fix_ok\": " << (VectorFonts::outline_fix_ok.load() ? "true" : "false") << ",\n"
         << "    \"outline_calls\": " << VectorFonts::outline_calls_count.load() << ",\n"
         << "    \"outline_corner_fixes\": " << VectorFonts::outline_corner_fixes_count.load() << ",\n"
         << "    \"outline_zero_diag_fixes\": " << VectorFonts::outline_zero_diag_fixes_count.load() << ",\n"
         << "    \"last_outline_width\": " << VectorFonts::last_outline_width.load() << ",\n"
         << "    \"last_outline_scale_x\": " << VectorFonts::last_outline_scale_x.load() << ",\n"
         << "    \"last_outline_scale_y\": " << VectorFonts::last_outline_scale_y.load() << ",\n"
         << "    \"apostrophe_wrap_fix_enabled\": " << (VectorFonts::apostrophe_wrap_fix_enabled ? "true" : "false") << ",\n"
         << "    \"apostrophe_wrap_fix_ok\": " << (VectorFonts::apostrophe_wrap_fix_ok.load() ? "true" : "false") << ",\n"
         << "    \"apostrophe_word_hits\": " << VectorFonts::apostrophe_word_hits.load() << ",\n"
         << "    \"apostrophe_kinsoku_skips\": " << VectorFonts::apostrophe_kinsoku_skips.load() << "\n"
         << "  },\n"
         << "  \"ui_polish\": {\n"
         << "    \"enabled\": " << (UIPolish::enabled ? "true" : "false") << ",\n"
         << "    \"mipmaps\": " << (UIPolish::mipmaps_enabled ? "true" : "false") << ",\n"
         << "    \"tilted_edge_aa\": " << (UIPolish::tilted_edge_aa_enabled ? "true" : "false") << ",\n"
         << "    \"hooks_installed\": " << UIPolish::hooks_installed.load() << ",\n"
         << "    \"window_pane_hooks\": " << UIPolish::window_pane_hooks.load() << ",\n"
         << "    \"window_pane_tagged\": " << UIPolish::window_pane_tagged.load() << ",\n"
         << "    \"window_pane_aa_skips\": " << UIPolish::window_pane_aa_skips.load() << ",\n"
         << "    \"crt_spec_upgrades\": " << UIPolish::crt_spec_upgrades.load() << ",\n"
         << "    \"logical_dim_overrides\": " << UIPolish::logical_dim_overrides.load() << ",\n"
         << "    \"built_mipchains\": " << UIPolish::built_mipchains.load() << ",\n"
         << "    \"mip_draws\": " << UIPolish::mip_draws.load() << ",\n"
         << "    \"tilted_aa_draws\": " << UIPolish::tilted_aa_draws.load() << "\n"
         << "  },\n"
         << "  \"frame_pacing\": {\n"
         << "    \"mode\": " << int(FramePacing::present_mode) << ",\n"
         << "    \"buffers\": " << FramePacing::Get().swapchain_buffers.load() << ",\n"
         << "    \"flags\": " << FramePacing::Get().swapchain_flags.load() << ",\n"
         << "    \"tearing_supported\": " << (FramePacing::Get().tearing_supported.load() ? "true" : "false") << ",\n"
         << "    \"sc_tearing\": " << (FramePacing::Get().swapchain_has_tearing.load() ? "true" : "false") << ",\n"
         << "    \"waitable\": " << (FramePacing::Get().waitable_active.load() ? "true" : "false") << ",\n"
         << "    \"present_hook\": " << (FramePacing::Get().present_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"xinput_hook\": " << (FramePacing::Get().xinput_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"raw_sync\": " << FramePacing::Get().raw_sync_interval.load() << ",\n"
         << "    \"sync2_frames\": " << FramePacing::Get().sync2_frames.load() << ",\n"
         << "    \"present_rva\": " << FramePacing::Get().present_caller_rva.load() << ",\n"
         << "    \"avg_ms\": " << FramePacing::Get().cached_avg_ms.load() << ",\n"
         << "    \"p99_ms\": " << FramePacing::Get().cached_p99_ms.load() << ",\n"
         << "    \"max_ms\": " << FramePacing::Get().cached_max_ms.load() << ",\n"
         << "    \"jitter_ms\": " << FramePacing::Get().cached_jitter_ms.load() << ",\n"
         << "    \"sleep_calls\": " << FramePacing::Get().sleep_calls.load() << ",\n"
         << "    \"sleep_max_ms\": " << FramePacing::Get().sleep_max_ms.load() << ",\n"
         << "    \"sleep_rva\": " << FramePacing::Get().sleep_last_rva.load() << ",\n"
         << "    \"dwm_calls\": " << FramePacing::Get().dwm_timing_calls.load() << ",\n"
         << "    \"staging_read_maps\": " << FramePacing::Get().staging_read_maps.load() << ",\n"
         << "    \"read_map_buf\": " << FramePacing::Get().read_map_buf.load() << ",\n"
         << "    \"read_map_tex\": " << FramePacing::Get().read_map_tex.load() << ",\n"
         << "    \"read_map_rw\": " << FramePacing::Get().read_map_rw.load() << ",\n"
         << "    \"read_map_4b_staging\": " << FramePacing::Get().read_map_buf_4b_staging.load() << ",\n"
         << "    \"read_map_rva_top\": " << FramePacing::Get().read_map_rva_top.load() << ",\n"
         << "    \"read_map_rva_caller\": " << FramePacing::Get().read_map_rva_caller.load() << ",\n"
         << "    \"read_map_rva_2\": " << FramePacing::Get().read_map_rvas[2].load() << ",\n"
         << "    \"read_map_rva_3\": " << FramePacing::Get().read_map_rvas[3].load() << ",\n"
         << "    \"particle_hook_ok\": " << (FramePacing::Get().particle_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"particle_stalls_avoided\": " << FramePacing::Get().particle_stalls_avoided.load() << ",\n"
         << "    \"buffer_lock_hook_ok\": " << (FramePacing::Get().buffer_lock_hook_ok.load() ? "true" : "false") << ",\n"
         << "    \"buffer_lock_no_stall\": " << (FramePacing::buffer_lock_no_stall ? "true" : "false") << ",\n"
         << "    \"buffer_stalls_avoided\": " << FramePacing::Get().buffer_stalls_avoided.load() << ",\n"
         << "    \"xinput_skips\": " << FramePacing::Get().xinput_cached_skips.load() << ",\n"
         << "    \"fast_loading_icon\": " << (FramePacing::fast_loading_icon ? "true" : "false") << ",\n"
         << "    \"loading_icon_patched\": " << (FramePacing::Get().loading_icon_applied.load() ? "true" : "false") << ",\n";
      {
         FramePacing::HitchEvent hitches[8]; // Newest first
         uint32_t hitch_count = 0;
         const FramePacing::HitchStats hs = FramePacing::GetHitches(hitches, uint32_t(std::size(hitches)), &hitch_count);
         js << "    \"hitch_count_25ms\": " << hs.hitch_count_25ms << ",\n"
            << "    \"hitch_count_50ms\": " << hs.hitch_count_50ms << ",\n"
            << "    \"load_stall_count\": " << hs.load_stall_count << ",\n"
            << "    \"worst_hitch_ms\": " << hs.worst_hitch_ms << ",\n"
            << "    \"worst_load_ms\": " << hs.worst_load_ms << ",\n"
            << "    \"recent_hitches\": [";
         for (uint32_t i = 0; i < hitch_count; ++i)
         {
            const FramePacing::HitchEvent& e = hitches[i];
            js << (i ? ",\n" : "\n")
               << "      { \"frame_idx\": " << e.frame_idx << ", \"dt_ms\": " << e.dt_ms
               << ", \"is_load_stall\": " << (e.is_load_stall ? "true" : "false")
               << ", \"blas\": " << e.blas << ", \"tex\": " << e.tex << ", \"uv\": " << e.uv
               << ", \"readback_kb\": " << e.readback_kb << ", \"releases\": " << e.releases
               << ", \"shaders\": " << e.shaders << ", \"ramps\": " << e.ramps
               << ", \"exec_wait_ms\": " << e.exec_wait_ms << ", \"cap_wait_ms\": " << e.cap_wait_ms
               << ", \"alloc_wait_ms\": " << e.alloc_wait_ms << ", \"so_gs\": " << e.so_gs << ", \"game_map_ms\": " << e.game_map_ms
               << ", \"tid\": " << e.tid << " }";
         }
         js << (hitch_count ? "\n    ]\n" : "]\n");
      }
      js << "  },\n"
         << "  \"track_c\": {\n"
         << "    \"skipped_shadow_draws\": " << Shadows::skipped_game_draws.load() << ",\n"
         << "    \"game_shadow_maps_filled\": " << (Shadows::game_maps_filled.load() ? "true" : "false") << ",\n"
         << "    \"skipped_water_passes\": " << PostUpgrades::water_passes_skipped.load() << ",\n"
         << "    \"skipped_ssr_mips\": " << PostUpgrades::ssr_mips_skipped.load() << ",\n"
         << "    \"skipped_ssr_depth\": " << PostUpgrades::ssr_depth_skipped.load() << ",\n"
         << "    \"idle_light_culling_frames\": " << VfxLights::idle_culling_frames.load() << ",\n"
         << "    \"skipped_hbao\": " << AmbientOcclusion::skipped_hbao_passes.load() << ",\n"
         << "    \"skipped_star\": " << DepthOfField::skipped_star_passes.load() << ",\n"
         << "    \"skipped_dof\": " << DepthOfField::skipped_dof_passes.load() << ",\n"
         << "    \"skipped_cloudheight\": " << Clouds::skipped_height_passes.load() << ",\n"
         << "    \"sampler_binds\": " << SamplerUpgrades::upgraded_binds.load() << ",\n"
         << "    \"sampler_draws\": " << SamplerUpgrades::upgraded_draws.load() << ",\n"
         << "    \"sampler_draws_kept\": " << SamplerUpgrades::kept_draws.load() << "\n"
         << "  },\n";
      const auto gp = GpuProfiler::GetSnapshot();
      js << "  \"gpu_profile\": {\n"
         << "    \"d11_samples\": " << gp.d11_samples << ",\n"
         << "    \"d12_samples\": " << gp.d12_samples << ",\n"
         << "    \"total_gpu_ms\": " << gp.d11[GpuProfiler::S11_TotalGpu].avg_ms << ",\n"
         << "    \"engine_gbuffer_ms\": " << gp.d11[GpuProfiler::S11_EngineGBuffer].avg_ms << ",\n"
         << "    \"engine_shadow_maps_ms\": " << gp.d11[GpuProfiler::S11_EngineShadowMaps].avg_ms << ",\n"
         << "    \"wid_shadow_mask_ms\": " << gp.d11[GpuProfiler::S11_WidAndShadowMask].avg_ms << ",\n"
         << "    \"luma_contact_shadows_ms\": " << gp.d11[GpuProfiler::S11_LumaContactShadows].avg_ms << ",\n"
         << "    \"luma_dxr_pre_pack_ms\": " << gp.d11[GpuProfiler::S11_LumaDxrPrePack].avg_ms << ",\n"
         << "    \"dxr_prelight_wait_ms\": " << gp.d11[GpuProfiler::S11_DxrPreLightWait].avg_ms << ",\n"
         << "    \"engine_deferred_light_ms\": " << gp.d11[GpuProfiler::S11_EngineDeferredLight].avg_ms << ",\n"
         << "    \"luma_dxr_refl_pack_ms\": " << gp.d11[GpuProfiler::S11_LumaDxrReflPack].avg_ms << ",\n"
         << "    \"dxr_refl_wait_ms\": " << gp.d11[GpuProfiler::S11_DxrReflWait].avg_ms << ",\n"
         << "    \"engine_forward_transp_ms\": " << gp.d11[GpuProfiler::S11_EngineForwardTransp].avg_ms << ",\n"
         << "    \"luma_dlaa_velocity_ms\": " << gp.d11[GpuProfiler::S11_LumaDlaaVelocity].avg_ms << ",\n"
         << "    \"luma_dlaa_ngx_ms\": " << gp.d11[GpuProfiler::S11_LumaDlaaNgx].avg_ms << ",\n"
         << "    \"luma_dlaa_steady_ms\": " << gp.d11[GpuProfiler::S11_LumaDlaaSteady].avg_ms << ",\n"
         << "    \"engine_post_fx_ms\": " << gp.d11[GpuProfiler::S11_EnginePostFx].avg_ms << ",\n"
         << "    \"final_composite_ms\": " << gp.d11[GpuProfiler::S11_FinalComposite].avg_ms << ",\n"
         << "    \"hud_and_copy_bb_ms\": " << gp.d11[GpuProfiler::S11_HudAndCopyBB].avg_ms << ",\n"
         << "    \"luma_display_comp_ms\": " << gp.d11[GpuProfiler::S11_LumaDisplayComp].avg_ms << ",\n"
         << "    \"dxr_total_ms\": " << gp.d12[GpuProfiler::S12_DxrTotal].avg_ms << ",\n"
         << "    \"dxr_prelight_ms\": " << gp.d12[GpuProfiler::S12_PreLightTotal].avg_ms << ",\n"
         << "    \"dxr_skin_blas_ms\": " << gp.d12[GpuProfiler::S12_SkinBlas].avg_ms << ",\n"
         << "    \"dxr_tlas_ms\": " << gp.d12[GpuProfiler::S12_TlasBuild].avg_ms << ",\n"
         << "    \"dxr_shadows_ray_ms\": " << gp.d12[GpuProfiler::S12_ShadowsRay].avg_ms << ",\n"
         << "    \"dxr_shadows_denoise_ms\": " << gp.d12[GpuProfiler::S12_ShadowsDenoise].avg_ms << ",\n"
         << "    \"dxr_gi_ray_ms\": " << gp.d12[GpuProfiler::S12_GiRay].avg_ms << ",\n"
         << "    \"dxr_gi_denoise_ms\": " << gp.d12[GpuProfiler::S12_GiDenoise].avg_ms << ",\n"
         << "    \"dxr_refl_total_ms\": " << gp.d12[GpuProfiler::S12_ReflTotal].avg_ms << ",\n"
         << "    \"dxr_hair_blas_ms\": " << gp.d12[GpuProfiler::S12_HairBlas].avg_ms << ",\n"
         << "    \"dxr_refl_ray_ms\": " << gp.d12[GpuProfiler::S12_ReflRay].avg_ms << ",\n"
         << "    \"refl_start_delay_ms\": " << gp.refl_start_delay_ms << ",\n"
         << "    \"refl_resume_delay_ms\": " << gp.refl_resume_delay_ms << ",\n"
         << "    \"volumetric_fog_ms\": " << gp.volumetric_fog_ms << ",\n"
         << "    \"total_gpu_p50_ms\": " << gp.total_gpu_pct.p50_ms << ",\n"
         << "    \"total_gpu_p95_ms\": " << gp.total_gpu_pct.p95_ms << ",\n"
         << "    \"dxr_refl_wait_p50_ms\": " << gp.dxr_refl_wait_pct.p50_ms << ",\n"
         << "    \"dxr_refl_wait_p95_ms\": " << gp.dxr_refl_wait_pct.p95_ms << ",\n"
         << "    \"refl_start_delay_p50_ms\": " << gp.refl_start_delay_pct.p50_ms << ",\n"
         << "    \"refl_start_delay_p95_ms\": " << gp.refl_start_delay_pct.p95_ms << ",\n"
         << "    \"refl_resume_delay_p50_ms\": " << gp.refl_resume_delay_pct.p50_ms << ",\n"
         << "    \"refl_resume_delay_p95_ms\": " << gp.refl_resume_delay_pct.p95_ms << ",\n"
         << "    \"refl_cpu_us\": " << gp.refl_cpu_us << ",\n"
         << "    \"prelight_cpu_us\": " << gp.prelight_cpu_us << ",\n"
         << "    \"dxr_refl_denoise_ms\": " << gp.d12[GpuProfiler::S12_ReflDenoise].avg_ms << "\n"
         << "  }\n"
         << "}\n";
      return js.str();
   }

   inline bool DumpTextureImmediate(ID3D11Device* dev, ID3D11Texture2D* src, const std::filesystem::path& out_base, std::string& written_path)
   {
      if (!dev || !src) return false;
      com_ptr<ID3D11DeviceContext> imm;
      dev->GetImmediateContext(&imm);
      if (!imm) return false;
      D3D11_TEXTURE2D_DESC d = {};
      src->GetDesc(&d);
      const uint32_t bpp = FrameSnapshot::PixelSize(d.Format);
      if (bpp == 0 || d.SampleDesc.Count != 1) return false;

      D3D11_TEXTURE2D_DESC sd = d;
      sd.MipLevels = 1; sd.ArraySize = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0; sd.MiscFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      com_ptr<ID3D11Texture2D> st;
      if (FAILED(dev->CreateTexture2D(&sd, nullptr, &st))) return false;
      imm->CopySubresourceRegion(st.get(), 0, 0, 0, 0, src, 0, nullptr);

      D3D11_MAPPED_SUBRESOURCE m = {};
      if (FAILED(imm->Map(st.get(), 0, D3D11_MAP_READ, 0, &m))) return false;
      std::error_code ec;
      std::filesystem::create_directories(out_base.parent_path(), ec);
      const std::string fname = out_base.stem().string() + "_" + std::to_string(d.Width) + "x" + std::to_string(d.Height) + "_f" + std::to_string(int(d.Format)) + ".raw";
      const auto final_path = out_base.parent_path() / fname;
      std::ofstream out(final_path, std::ios::binary | std::ios::trunc);
      const size_t row = size_t(d.Width) * bpp;
      for (uint32_t y = 0; y < d.Height; y++)
         out.write(reinterpret_cast<const char*>(m.pData) + size_t(y) * m.RowPitch, row);
      imm->Unmap(st.get(), 0);
      written_path = final_path.string();
      return out.good();
   }

   inline bool ApplySetting(const std::string& key, const std::string& val, DeviceData& device_data)
   {
      const float fv = std::strtof(val.c_str(), nullptr);
      const bool bv = (val == "1" || val == "true" || val == "on");
      bool matched = true;
      if (key == "rt_shadows") DXRPasses::rt_shadows = bv;
      else if (key == "rt_gi") DXRPasses::rt_gi = bv;
      else if (key == "chara_env_blend") DXRPasses::chara_env_blend = bv;
      else if (key == "tame_character_rim") CharacterShading::tame_character_rim = bv;
      else if (key == "rt_reflections") DXRPasses::rt_reflections = bv;
      else if (key == "split_screen_ab") DXRPasses::split_screen_ab = bv;
      else if (key == "sun_softness") DXRPasses::sun_softness = std::clamp(fv, 0.25f, 3.f);
      else if (key == "gi_strength") DXRPasses::gi_strength = std::clamp(fv, 0.f, 2.5f);
      else if (key == "refl_strength") DXRPasses::refl_strength = std::clamp(fv, 0.25f, 2.f);
      else if (key == "hide_hud") DebugTools::hide_hud = bv;
      else if (key == "fix_school_map_hud") DebugTools::fix_school_map_hud = bv;
      else if (key == "present_mode") FramePacing::present_mode = FramePacing::PresentMode(std::clamp(int(fv), 0, 2));
      else if (key == "fps_limit") FramePacing::fps_limit = fv < 1.f ? 0.f : std::clamp(fv, 30.f, 240.f);
#if DEVELOPMENT
      else if (key == "frame_latency") FramePacing::dev_frame_latency = std::clamp(int(fv), 1, 4);
      else if (key == "frame_generation") { const int iv = int(fv); FrameGeneration::repeat = iv == 2; FrameGeneration::chosen = iv == 1 ? int(FrameGeneration::UserBackend::Auto) : int(FrameGeneration::UserBackend::Off); }
      else if (key == "fg_backend")
      {
         FrameGeneration::repeat = false;
         FrameGeneration::dev_force_fsr_dx11 = false;
         if (val == "off" || val == "0") FrameGeneration::chosen = int(FrameGeneration::UserBackend::Off);
         else if (val == "auto" || val == "1") FrameGeneration::chosen = int(FrameGeneration::UserBackend::Auto);
         else if (val == "dlss" || val == "2") FrameGeneration::chosen = int(FrameGeneration::UserBackend::DLSS);
         else if (val == "fsr" || val == "3") FrameGeneration::chosen = int(FrameGeneration::UserBackend::FSR);
         else if (val == "xess" || val == "4") FrameGeneration::chosen = int(FrameGeneration::UserBackend::XeSS);
         else if (val == "fsr_dx11" || val == "5") { FrameGeneration::dev_force_fsr_dx11 = true; FrameGeneration::chosen = int(FrameGeneration::UserBackend::FSR); }
      }
      else if (key == "fg_queue") FrameGeneration::queue_length = std::clamp(int(fv), 1, 8);
      else if (key == "fg_ignore_hz") FrameGeneration::dev_ignore_refresh_rate = bv;
      else if (key == "fg_debug") FrameGeneration::debug_view = bv;
      else if (key == "fg_clean") FrameGeneration::use_clean = bv;
      else if (key == "fg_dilate_mode") FrameGeneration::dev_dlssg_dilate_mode = std::clamp(int(fv), 0, 6);
      else if (key == "fg_color_thresh") FrameGeneration::dev_dlssg_color_thresh = std::clamp(fv, 0.f, 1.f);
      else if (key == "fg_depth_scale") FrameGeneration::dev_dlssg_depth_scale = std::clamp(fv, 0.f, 50.f);
      else if (key == "fg_min_sep") FrameGeneration::dev_dlssg_min_sep = std::clamp(fv, 0.f, 200.f);
      else if (key == "fg_near_far") FrameGeneration::dev_dlssg_near_far = std::clamp(fv, 0.f, 20000.f);
      else if (key == "fg_jitter_scale") FrameGeneration::dev_dlssg_jitter_scale = std::clamp(fv, -2.f, 2.f);
      else if (key == "fg_dump") { FrameGeneration::dump_folder = ipc_dir; FrameGeneration::dump_step = (std::max)(2, int(fv)); }
      else if (key == "record_presents") FrameGeneration::RecordPresentTimes(FramePacing::Get().active_swapchain, std::clamp(fv, 0.5f, 60.f), ipc_dir / "present_times.tsv");
      else if (key == "profile_draws") { DrawProfiler::path = ipc_dir / "draw_profile.tsv"; DrawProfiler::armed = true; }
#endif
      else matched = false;
      if (matched) return true;

      if (key == "buffer_lock_no_stall") FramePacing::buffer_lock_no_stall = bv;
      else if (key == "particle_nonblocking_readback") FramePacing::particle_nonblocking_readback = bv;
      else if (key == "fast_loading_icon") FramePacing::fast_loading_icon = bv;
      else if (key == "sampler_upgrades") SamplerUpgrades::enabled = bv;
      else if (key == "skip_dead_hbao") AmbientOcclusion::skip_dead_hbao = bv;
      else if (key == "skip_dead_post") DepthOfField::skip_dead_post = bv;
      else if (key == "free_cam") { CameraTools::free_cam = bv; if (bv) CameraTools::ResetFreeCam(); }
      else if (key == "unlock_low_angles") CameraTools::unlock_low_angles = bv;
      else if (key == "dressing_room_tilt") CameraTools::restore_dressing_room_tilt = bv;
      else if (key == "cutscene_wiggle") CameraTools::cutscene_wiggle = bv;
      else if (key == "smooth_follow") CameraTools::smooth_follow = bv;
      else if (key == "smooth_follow_strength") CameraTools::smooth_follow_strength = std::clamp(fv, 0.f, 1.f);
      else if (key == "dxr_collision") CameraTools::dxr_collision = bv;
      else if (key == "zoom_scale") CameraTools::zoom_scale = std::clamp(fv, 0.05f, 2.f);
      else if (key == "eye_height_offset") CameraTools::eye_height_offset = std::clamp(fv, -120.f, 120.f);
      else if (key == "target_height_offset") CameraTools::target_height_offset = std::clamp(fv, -80.f, 80.f);
      else if (key == "fov_offset_deg") CameraTools::fov_offset_deg = std::clamp(fv, -30.f, 45.f);
      else if (key == "extended_far_clip") CameraTools::extended_far_clip = bv;
      else if (key == "battle_depth_precision") DepthPrecision::enabled = bv;
      else if (key == "text_resolution") VectorFonts::text_resolution_enabled = bv;
      else if (key == "exact_glyphs") VectorFonts::exact_glyphs_enabled = bv;
      else if (key == "outline_fix") VectorFonts::outline_fix_enabled = bv;
      else if (key == "apostrophe_wrap_fix") VectorFonts::apostrophe_wrap_fix_enabled = bv;
      else if (key == "vector_fonts_reset_line") VectorFonts::ResetLineMetrics();
      else if (key == "ui_polish") UIPolish::enabled = bv;
      else if (key == "ui_polish_mips") UIPolish::mipmaps_enabled = bv;
      else if (key == "ui_polish_tilted_aa") UIPolish::tilted_edge_aa_enabled = bv;
      else if (key == "fix_yuzu_hair") HairMaterialFix::enabled = bv;
      else if (key == "cloth_fix") ClothFix::enabled = bv;
      else if (key == "fast_load") FastLoad::enabled = bv;
      else if (key == "fast_load_log") FastLoad::log_archives = bv;
      else if (key == "virtual_pad") { CameraTools::virtual_pad_active = bv; if (!bv) { CameraTools::virtual_rx = CameraTools::virtual_ry = 0.f; CameraTools::virtual_r3 = false; } }
      else if (key == "virtual_rx") { CameraTools::virtual_pad_active = true; CameraTools::virtual_rx = std::clamp(fv, -1.f, 1.f); }
      else if (key == "virtual_ry") { CameraTools::virtual_pad_active = true; CameraTools::virtual_ry = std::clamp(fv, -1.f, 1.f); }
      else if (key == "virtual_r3") { CameraTools::virtual_pad_active = true; CameraTools::virtual_r3 = bv; }
      else if (key == "dlaa") { DLAA::enabled = bv; GpuProfiler::ResetStats(); }
      else if (key == "sr") { if (!NativeSettingsUI::callbacks.set_sr) return false; NativeSettingsUI::callbacks.set_sr(device_data, std::clamp(int(fv), 0, 5)); GpuProfiler::ResetStats(); } // SR::UserType
      else if (key == "dlss_preset") { dlss_render_preset = static_cast<unsigned int>(std::clamp(int(fv + 0.5f), 0, 15)); device_data.force_reset_sr = true; GpuProfiler::ResetStats(); }
      else if (key == "shadows") Shadows::enabled = bv;
      else if (key == "keep_game_shadow_maps") Shadows::keep_game_maps = bv; // On before a snapshot for the offline shadow tests
      else if (key == "ao") AmbientOcclusion::enabled = bv;
      else if (key == "contact_shadows") AmbientOcclusion::contact_shadows = bv;
      else if (key == "volumetric_fog") VolumetricFog::enabled = bv;
      else if (key == "vol_fog_shafts") VolumetricFog::shaft_strength = std::clamp(fv, 0.f, 3.f);
      else if (key == "vol_fog_contrast") VolumetricFog::shadow_contrast = std::clamp(fv, 0.f, 1.5f);
      else if (key == "upgrade_reflections") PostUpgrades::upgrade_reflections = bv;
      else if (key == "upgrade_water") PostUpgrades::upgrade_water = bv;
      else if (key == "always_animate_water") PostUpgrades::always_animate_water = bv;
      else if (key == "full_res_freeze_frames") FreezeFrame::enabled = bv;
      else if (key == "sprint_enabled") QoLTools::sprint_enabled = bv;
      else if (key == "always_sprint") QoLTools::always_sprint = bv;
      else if (key == "sprint_multiplier") QoLTools::sprint_multiplier = std::clamp(fv, 1.0f, 4.0f);
      else if (key == "force_sprint_test") QoLTools::force_sprint_test.store(bv, std::memory_order_relaxed);
      else if (key == "smooth_360_movement") QoLTools::smooth_360_movement = bv;
      else if (key == "fix_foot_slide") QoLTools::fix_foot_slide = bv;
      else if (key == "cutscene_autoplay") QoLTools::cutscene_autoplay = bv;
      else if (key == "autoplay_delay_sec") QoLTools::autoplay_delay_sec = std::clamp(fv, 0.2f, 5.f);
      else if (key == "autoplay_indicator") QoLTools::autoplay_indicator = bv;
      else if (key == "skip_fmv") QoLTools::skip_fmv = bv;
      else if (key == "battle_speed_enabled") QoLTools::battle_speed_enabled = bv;
      else if (key == "battle_speed_scale") QoLTools::battle_speed_scale = std::clamp(fv, 1.0f, 2.5f);
      else if (key == "battle_speed_indicator") QoLTools::battle_speed_indicator = bv;
      else if (key == "extended_draw_distance") QoLTools::extended_draw_distance = bv;
      else if (key == "draw_distance_scale") QoLTools::draw_distance_scale = std::clamp(fv, 1.0f, 3.0f);
      else if (key == "skip_startup_logos") QoLTools::skip_startup_logos = bv;
      else if (key == "mute_in_background") QoLTools::mute_in_background = bv;
      else if (key == "auto_hide_cursor") WindowFix::auto_hide_cursor = bv;
      else if (key == "vfx_lights") VfxLights::enabled = bv;
      else if (key == "vfx_lights_strength") VfxLights::strength = std::clamp(fv, 0.f, 3.f);
      else if (key == "world_emissive_lights") VfxLights::emissive_enabled = bv;
      else if (key == "world_emissive_strength") VfxLights::emissive_strength = std::clamp(fv, 0.f, 3.f);
      else if (key == "soft_particles") VfxLights::soft_particles = bv;
      else if (key == "soft_particle_strength") VfxLights::soft_particle_strength = std::clamp(fv, 0.f, 1.f);
      else if (key == "soft_particle_char_cm") VfxLights::soft_particle_char_cm = std::clamp(fv, 1.f, 20.f);
      else if (key == "soft_particle_scene_cm") VfxLights::soft_particle_scene_cm = std::clamp(fv, 2.f, 60.f);
      else if (key == "cutscene_dof") CutsceneFocus::enabled = bv;
      else if (key == "cutscene_dof_strength") CutsceneFocus::strength = std::clamp(fv, 0.f, 2.f);
      else if (key == "fix_4k_dof_scale") CutsceneFocus::fix_4k_dof_scale = bv;
      else if (key == "cutscene_dof_focus") CutsceneFocus::live_focus_cm = fv;
      else if (key == "cutscene_dof_aperture") CutsceneFocus::live_aperture = fv;
      else if (key == "cutscene_dof_reload") CutsceneFocus::reload_overrides = true;
      else if (key == "controller_prompts") ControllerPrompts::mode = ControllerPrompts::LayoutMode(val == "xbox" ? 1 : val == "playstation" ? 2 : val == "switch" ? 3 : std::clamp(int(fv), 0, 3));
      else if (key == "smooth_skin_sss") PostUpgrades::smooth_skin_sss = bv;
      else if (key == "steady_outlines") CharacterShading::steady_outlines = bv;
      else if (key == "continuous_outlines") CharacterShading::continuous_outlines = bv;
      else if (key == "outline_fog_blend") CharacterShading::outline_fog_blend_enabled = bv;
      else if (key == "cull_keep_radius") CullingFix::keep_radius_m = std::clamp(fv, 0.f, 50.f);
      else if (key == "cull_fix") CullingFix::enabled = bv;
      else if (key == "disable_software_occluder") CullingFix::disable_software_occluder = bv;
      else if (key == "restore_rail_walls") CullingFix::restore_rail_walls_in_freecam = bv;
      else if (key == "camera_fade_sphere") Shadows::camera_fade_sphere = bv;
      else if (key == "clip_fade_world") CullingFix::disable_native_world_fade = bv;
      else if (key == "clip_fade_chara") CullingFix::disable_native_chara_fade = bv;
      else if (key == "hdr_highlights") { cb_luma_global_settings.GameSettings.HDRHighlights = std::clamp(fv, 0.f, 2.f); device_data.cb_luma_global_settings_dirty = true; }
      else if (key == "hdr_effects") { cb_luma_global_settings.GameSettings.HDREffects = std::clamp(fv, 0.f, 3.f); device_data.cb_luma_global_settings_dirty = true; }
      else return false;
      return true;
   }

   inline void OnPresent(ID3D11Device* dev, DeviceData& device_data, DXRPasses::DeviceState& dxr_state)
   {
      Init();
      if (ipc_dir.empty()) return;

      present_counter++;
      const auto now = std::chrono::steady_clock::now();
      const float elapsed = std::chrono::duration<float>(now - last_fps_tp).count();
      if (elapsed >= 0.5f)
      {
         smooth_fps = float(present_counter - last_fps_frames) / elapsed;
         last_fps_frames = present_counter;
         last_fps_tp = now;
         WriteAtomic(heartbeat_path, BuildStatusJson(0, true, "heartbeat", device_data, dxr_state));
      }

      VirtualPad::TickPresent();

      // Consecutive-frame burst capture (Tier 1 stationary temporal-jitter detector + Tier 3 motion burst!)
      if (pending_burst_total > 0)
      {
         FramePacing::SuppressNextSample(2);
         com_ptr<ID3D11Texture2D> bb;
         {
            const std::shared_lock lock(device_data.mutex);
            if (!device_data.swapchains.empty())
            {
               auto* sc = *device_data.swapchains.begin();
               auto* nsc = reinterpret_cast<IDXGISwapChain*>(sc->get_native());
               if (nsc) nsc->GetBuffer(sc->get_current_back_buffer_index(), IID_PPV_ARGS(&bb));
            }
         }
         char tag[32];
         snprintf(tag, sizeof(tag), "frame_%02d", pending_burst_idx);
         std::string written;
         if (bb) DumpTextureImmediate(dev, bb.get(), pending_burst_dir / tag, written);
         if (!pending_burst_aov.empty())
         {
            std::shared_ptr<DXRPasses::SharedTextureSet> tex;
            {
               const std::lock_guard lock(dxr_state.exec_mutex);
               tex = dxr_state.active_tex;
            }
            ID3D11Texture2D* src = nullptr;
            if (tex)
            {
               if (pending_burst_aov == "shadow") src = tex->sh_shadow_raw.tex11.Get();
               else if (pending_burst_aov == "gi") src = tex->sh_gi_raw.tex11.Get();
               else if (pending_burst_aov == "refl") src = tex->sh_refl_raw.tex11.Get();
               else if (pending_burst_aov == "scene") src = tex->sh_scene.tex11.Get();
            }
            if (src)
            {
               char atag[48];
               snprintf(atag, sizeof(atag), "aov_%s_%02d", pending_burst_aov.c_str(), pending_burst_idx);
               DumpTextureImmediate(dev, src, pending_burst_dir / atag, written);
            }
         }
         pending_burst_idx++;
         if (pending_burst_idx >= pending_burst_total)
         {
            const std::string out_dir_str = pending_burst_dir.string();
            pending_burst_total = 0;
            pending_burst_idx = 0;
            WriteAtomic(resp_path, BuildStatusJson(pending_seq, true, out_dir_str, device_data, dxr_state));
            pending_seq = 0;
         }
         return;
      }

      // Check deferred commands (wait_frames / pad_tap / snapshot)
      if (pending_wait_frames > 0)
      {
         if (--pending_wait_frames == 0)
         {
            if (pending_tap_release_wait > 0)
            {
               VirtualPad::Release();
               pending_wait_frames = pending_tap_release_wait;
               pending_tap_release_wait = 0;
               return;
            }
            WriteAtomic(resp_path, BuildStatusJson(pending_seq, true, "waited", device_data, dxr_state));
            pending_seq = 0;
         }
         return;
      }
      if (pending_snapshot)
      {
         if (FrameSnapshot::IsIdle())
         {
            pending_snapshot = false;
            WriteAtomic(resp_path, BuildStatusJson(pending_seq, true, FrameSnapshot::last_written_folder, device_data, dxr_state));
            pending_seq = 0;
         }
         return;
      }
      if (pending_hud_dump)
      {
         if (!DebugTools::IsHudDumpPending())
         {
            pending_hud_dump = false;
            WriteAtomic(resp_path, BuildStatusJson(pending_seq, true, DebugTools::GetLastHudDumpPath(), device_data, dxr_state));
            pending_seq = 0;
         }
         return;
      }
      if (pending_event)
      {
         bool event_ok = false;
         std::string event_msg;
         if (EventLauncher::Poll(event_ok, event_msg))
         {
            pending_event = false;
            WriteAtomic(resp_path, BuildStatusJson(pending_seq, event_ok, event_msg, device_data, dxr_state));
            pending_seq = 0;
         }
         return;
      }

      // Ultra-fast idle check (~1 microsecond)
      if (GetFileAttributesW(cmd_path.c_str()) == INVALID_FILE_ATTRIBUTES) return;

      std::string line;
      {
         std::ifstream in(cmd_path);
         std::getline(in, line);
      }
      // If writer is mid-rename, leave cmd_path intact and retry next frame (eliminates rare IPC timeouts!)
      if (line.empty()) return;
      std::error_code ec;
      std::filesystem::remove(cmd_path, ec);

      std::istringstream ss(line);
      uint64_t seq = 0;
      std::string cmd;
      ss >> seq >> cmd;
      if (cmd.empty()) return;

      bool ok = true;
      std::string msg = "ok";

      if (cmd == "ping" || cmd == "status")
      {
         msg = "status";
      }
      else if (cmd == "set")
      {
         std::string k, v;
         ss >> k >> v;
         ok = ApplySetting(k, v, device_data);
         msg = ok ? ("set " + k + "=" + v) : ("unknown key: " + k);
      }
      else if (cmd == "cam_look")
      {
         float ex = 0, ey = 0, ez = 0, lx = 0, ly = 0, lz = 0;
         if (ss >> ex >> ey >> ez >> lx >> ly >> lz)
            CameraTools::SetFreeCamLookAt(ex, ey, ez, lx, ly, lz);
         else { ok = false; msg = "usage: cam_look ex ey ez lx ly lz"; }
      }
      else if (cmd == "cam_pose")
      {
         float ex = 0, ey = 0, ez = 0, yaw = 0, pitch = 0;
         if (ss >> ex >> ey >> ez >> yaw >> pitch)
            CameraTools::SetFreeCamPose(ex, ey, ez, yaw, pitch);
         else { ok = false; msg = "usage: cam_pose ex ey ez yaw pitch"; }
      }
      else if (cmd == "cam_orbit")
      {
         float dy = 0, dp = 0, ds = 1.f;
         if (ss >> dy >> dp >> ds)
            ok = CameraTools::SetOrbitAroundGameLook(dy, dp, ds);
         else { ok = false; msg = "usage: cam_orbit dyaw_deg dpitch_deg dist_scale"; }
      }
      else if (cmd == "cam_release")
      {
         CameraTools::free_cam = false;
      }
      else if (cmd == "reload_dxr")
      {
         ok = DXRPasses::ReloadPipelines(dxr_state);
         msg = ok ? "reloaded DXR SM 6.5 pipelines" : "failed to reload DXR pipelines";
      }
      else if (cmd == "reload_shaders")
      {
         needs_load_shaders = true;
         msg = "triggered Luma SM 5.0 shader reload";
      }
      else if (cmd == "pad")
      {
         float lx = 0, ly = 0, rx = 0, ry = 0;
         std::string btns = "none";
         int frames = 30;
         if (ss >> lx >> ly >> rx >> ry >> btns >> frames)
         {
            frames = std::clamp(frames, 1, 600);
            VirtualPad::Set(lx, ly, rx, ry, VirtualPad::ParseButtons(btns), frames);
            pending_seq = seq;
            pending_wait_frames = frames;
            pending_tap_release_wait = 0;
            return;
         }
         ok = false; msg = "usage: pad lx ly rx ry buttons frames";
      }
      else if (cmd == "pad_async")
      {
         float lx = 0, ly = 0, rx = 0, ry = 0;
         std::string btns = "none";
         int frames = 60;
         if (ss >> lx >> ly >> rx >> ry >> btns >> frames)
         {
            VirtualPad::Set(lx, ly, rx, ry, VirtualPad::ParseButtons(btns), std::clamp(frames, 1, 1800));
            msg = "pad_async set";
         }
         else { ok = false; msg = "usage: pad_async lx ly rx ry buttons frames"; }
      }
      else if (cmd == "pad_tap")
      {
         std::string btns;
         int hold = 5, wait = 15;
         if (ss >> btns)
         {
            ss >> hold >> wait;
            hold = std::clamp(hold, 1, 60);
            wait = std::clamp(wait, 1, 180);
            VirtualPad::Set(0.f, 0.f, 0.f, 0.f, VirtualPad::ParseButtons(btns), hold + 2);
            pending_seq = seq;
            pending_wait_frames = hold;
            pending_tap_release_wait = wait;
            return;
         }
         ok = false; msg = "usage: pad_tap buttons [hold_frames] [wait_frames]";
      }
      else if (cmd == "dik_hold")
      {
         std::string keys;
         int hold = 8, wait = 15;
         if (ss >> keys)
         {
            ss >> hold >> wait;
            hold = std::clamp(hold, 1, 600);
            wait = std::clamp(wait, 1, 180);
            if (VirtualPad::SetKeys(keys, hold + 2))
            {
               pending_seq = seq;
               pending_wait_frames = hold;
               pending_tap_release_wait = wait;
               return;
            }
            ok = false; msg = "no valid DIK keys in: " + keys;
         }
         else { ok = false; msg = "usage: dik_hold keys_csv [hold_frames] [wait_frames]"; }
      }
      else if (cmd == "dik_async")
      {
         std::string keys;
         int hold = 60;
         if (ss >> keys)
         {
            ss >> hold;
            ok = VirtualPad::SetKeys(keys, std::clamp(hold, 1, 1800));
            msg = ok ? "dik_async set" : ("no valid DIK keys in: " + keys);
         }
         else { ok = false; msg = "usage: dik_async keys_csv [hold_frames]"; }
      }
      else if (cmd == "pad_release")
      {
         VirtualPad::Release();
         msg = "pad released";
      }
      else if (cmd == "grab_burst")
      {
         int count = 8;
         std::string out_dir, aov;
         if (ss >> count >> out_dir)
         {
            ss >> aov;
            if (aov == "none" || aov == "-") aov.clear();
            FramePacing::SuppressNextSample(2);
            pending_seq = seq;
            pending_burst_total = std::clamp(count, 2, 16);
            pending_burst_idx = 0;
            pending_burst_dir = out_dir;
            pending_burst_aov = aov;
            std::error_code ec2;
            std::filesystem::create_directories(pending_burst_dir, ec2);
            return;
         }
         ok = false; msg = "usage: grab_burst count out_dir [aov]";
      }
      else if (cmd == "wait_frames")
      {
         int n = 1; ss >> n;
         pending_seq = seq;
         pending_wait_frames = std::clamp(n, 1, 300);
         return;
      }
      else if (cmd == "snapshot")
      {
         std::string tag; ss >> tag;
         if (FrameSnapshot::TriggerRemote(tag))
         {
            pending_seq = seq;
            pending_snapshot = true;
            return;
         }
         ok = false; msg = "snapshot busy or disabled";
      }
      else if (cmd == "dump_hud")
      {
         if (DebugTools::RequestHudDump(ipc_dir / "hud_dump.tsv"))
         {
            pending_seq = seq;
            pending_hud_dump = true;
            return;
         }
         ok = false; msg = "hud_dump already pending";
      }
      else if (cmd == "grab")
      {
         FramePacing::SuppressNextSample(2);
         std::string out_p; std::getline(ss >> std::ws, out_p);
         ok = false;
         com_ptr<ID3D11Texture2D> bb;
         {
            const std::shared_lock lock(device_data.mutex);
            if (!device_data.swapchains.empty())
            {
               auto* sc = *device_data.swapchains.begin();
               auto* nsc = reinterpret_cast<IDXGISwapChain*>(sc->get_native());
               if (nsc) nsc->GetBuffer(sc->get_current_back_buffer_index(), IID_PPV_ARGS(&bb));
            }
         }
         if (bb && !out_p.empty())
         {
            std::string written;
            ok = DumpTextureImmediate(dev, bb.get(), out_p, written);
            msg = ok ? written : "grab write failed";
         }
         else msg = "no swapchain backbuffer";
      }
      else if (cmd == "grab_aov")
      {
         FramePacing::SuppressNextSample(2);
         std::string which, out_p;
         ss >> which; std::getline(ss >> std::ws, out_p);
         std::shared_ptr<DXRPasses::SharedTextureSet> tex;
         {
            const std::lock_guard lock(dxr_state.exec_mutex);
            tex = dxr_state.active_tex;
         }
         ID3D11Texture2D* src = nullptr;
         if (tex)
         {
            if (which == "shadow") src = tex->sh_shadow_raw.tex11.Get();
            else if (which == "gi") src = tex->sh_gi_raw.tex11.Get();
            else if (which == "refl") src = tex->sh_refl_raw.tex11.Get();
            else if (which == "scene") src = tex->sh_scene.tex11.Get();
            else if (which == "depth") src = tex->sh_half_depth.tex11.Get();
            else if (which == "normal") src = tex->sh_normal.tex11.Get();
         }
         std::string written;
         ok = src && !out_p.empty() && DumpTextureImmediate(dev, src, out_p, written);
         msg = ok ? written : ("grab_aov failed for " + which);
      }
      else if (EventLauncher::HandleCommand(cmd, ss, ok, msg, pending_event))
      {
         if (pending_event) { pending_seq = seq; return; }
      }
      else
      {
         ok = false; msg = "unknown command: " + cmd;
      }

      WriteAtomic(resp_path, BuildStatusJson(seq, ok, msg, device_data, dxr_state));
   }
}

#endif // DEVELOPMENT
