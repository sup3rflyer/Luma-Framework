#define GAME_BLUE_REFLECTION 1

#define DISABLE_AUTO_DEBUGGER 1
// The game runs fullscreen, message boxes would lock it up
#define PREFER_OVERLAY_MESSAGE_ASSERTS 1
// The game also links d3d9 (video playback)
#define CHECK_GRAPHICS_API_COMPATIBILITY 1
// Needed by "OpaqueAlpha" and "UnormRange"
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// Needed by "SaturateOutput" and "UnormRange"
#define LUMA_PATCH_BYTECODE_SYNC 1
// Needed by "DLAA"
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1

#include "..\..\Core\core.hpp"

#include "includes\com_array.h"
#include "includes\hook_memory.h"
#include "includes\ramp_upgrade.h"
#include "includes\opaque_alpha.h"
#include "includes\saturate_output.h"
#include "includes\unorm_range.h"
#include "includes\shader_lookup.h"
#include "includes\emission.h"
#include "includes\hdr_output.h"
#include "includes\light_shafts.h"
#include "includes\depth_of_field.h"
#include "includes\shadows.h"
#include "includes\volumetric_fog.h"
#include "includes\cutscene_focus.h"
#include "includes\clouds.h"
#include "includes\bloom.h"
#include "includes\ambient_occlusion.h"
#include "includes\character_shading.h"
#include "includes\video_hdr.h"
#include "includes\draw_profiler.h"
#include "includes\gpu_profiler.h"
#include "includes\buffer_report.h"
#include "includes\frame_snapshot.h"
#include "includes\render_scale.h"
#include "includes\cloth_fix.h"
#include "includes\focus_fix.h"
#include "includes\frame_generation.h"
#include "includes\dlaa.h"
#include "includes\post_upgrades.h"
#include "includes\sampler_upgrades.h"
#include "includes\camera_tools.h"
#include "includes\depth_precision.h"
#include "includes\qol_tools.h"
#include "includes\fast_load.h"
#include "includes\vector_fonts.h"
#include "includes\culling_fix.h"
#include "includes\debug_tools.h"
#include "includes\freeze_frame.h"
#include "includes\window_fix.h"
#include "includes\controller_prompts.h"
#include "includes\ui_polish.h"
#include "includes\dxr_passes.h"
#include "includes\vfx_lights.h"
#if DEVELOPMENT
#include "includes\shader_names.h"
#include "includes\virtual_pad.h"
#endif
#include "includes\frame_pacing.h"
#include "includes\native_settings_ui.h"
#if DEVELOPMENT
#include "includes\event_launcher.h"
#include "includes\dev_ipc.h"
#endif

namespace
{
   // "PostEffectSimHDRAndDOF": FXAA + exposure + DoF + bloom/star/flare/light shafts + color + vignette + tonemap + gamma, all in one pass
   ShaderHashesList shader_hashes_final_composite;

   // On, unless there is a "luma-upgrades.off" next to the addon. Development builds are the other way around: off, unless there is a "luma-upgrades.on".
   bool buffer_upgrades = false;
   bool ramp_upgrades = false;

   struct Switch
   {
      const char* key;
      const char* label;
      const char* tooltip;
      bool* value;
   };
   // Saved by key. All of them need the buffer upgrades
   constexpr Switch switches[] = {
      { "SmoothLightShafts", "Smooth Light Shafts", "Light shafts without visible steps. Same length, brightness and colour as the original.\nWithout this, \"Light Shaft Contrast\" does nothing either.", &LightShafts::enabled },
      { "CutsceneDepthOfField", "Cutscene Depth of Field", "Adds cinematic depth of field focused on the speaking or framed character in cutscene shots that the game leaves ungraded.\nGraded shots keep the original author's focus and aperture (with 4K focus-zone accuracy restored).", &CutsceneFocus::enabled },
      { "SmoothClouds", "Smoother Clouds", "Draws the clouds in full detail, without steps, corners and rings. Shapes, movement and light stay the original's.", &Clouds::enabled },
      { "SoftBloom", "Softer Bloom", "The glow of bright light fades out softly and further, instead of ending in a narrow halo. The amount of light stays the original's.", &Bloom::enabled },
      { "ImprovedDepthOfField", "Improved Depth of Field", "Finer blur with less flicker. Focus and strength are the original's.", &DepthOfField::enabled },
      { "AdaptiveDepthOfField", "Adaptive Depth of Field", "Adapts focus & blur to camera angle: clearer distant vistas when looking ahead, closer optical bokeh when looking down (strongest in The Common).", &DepthOfField::adaptive },
      { "ImprovedShadows", "Improved Shadows", "Shadows reach the feet, and surfaces no longer shade themselves in stripes and triangles.", &Shadows::enabled },
      { "ShadowDistanceBlur", "Shadow Distance Blur", "Shadows on both surroundings and characters get softer with the distance to what casts them.", &Shadows::distance_blur },
      { "SharpCloseShadows", "Sharp Close Shadows", "A finer shadow map for what is close to the camera, where the game's covers a long distance, as in the Heartscape.\nRemoves the steps along the edges of shadows, and draws the objects that cast them once more.", &Shadows::close_up },
      { "ImprovedAmbientOcclusion", "Improved Ambient Occlusion", "Fine, clean shade in corners and where things touch, instead of wide dark bands along walls and around feet.\nSurfaces also pass on rich pastel bounce light to surroundings and characters.", &AmbientOcclusion::enabled },
      { "ContactShadows", "Contact Shadows", "Adds crisp full-resolution screen-space contact shadows under shoes, furniture legs, flowers, grass, and fingers.", &AmbientOcclusion::contact_shadows },
      { "SoftSkinEdges", "Soft Skin Edges", "The edges of shadows on skin change warmly from light to dark, instead of in a hard red or green line.", &CharacterShading::soft_skin_edges },
      { "SmoothToonEdges", "Smooth Toon Edges", "The steps between light and shadow on characters are drawn without jagged edges, and stay as sharp as they are. Very narrow highlights on cloth sparkle less.", &CharacterShading::smooth_toon_edges },
      { "LimitHairGlints", "Limit Hair Glints", "Single strands of hair no longer flash in plain white. Ordinary highlights don't change.", &CharacterShading::limit_hair_glints },
      { "ContinuousOutlines", "Tapered Outlines", "Smoothly tapers terminating character crease outlines to fine tips without flickering or blunt stubs while preserving full vanilla ink weight on outer silhouettes and exact DLAA motion vectors.", &CharacterShading::continuous_outlines },
      { "SteadyOutlines", "Steady Outlines", "Distant sub-pixel outlines (< 0.9 px) stay smooth and fade gently instead of breaking into crawling dashes, while close/medium lines keep full ink opacity.", &CharacterShading::steady_outlines },
      { "OutlineFogBlend", "Outline Fog Blend", "Blends distant character cel outlines 50% into the scene's height fog and atmospheric scattering so characters in haze stay grounded without pitch-dark ink.", &CharacterShading::outline_fog_blend_enabled },
      { "SmoothSkinSSS", "Smooth Skin Subsurface", "Replaces the game's skin diffusion blur with a depth- and skin-mask-aware pass. Fixes ghost 'shell echo' outlines around hands, neck and jaw while keeping warm skin glow.", &PostUpgrades::smooth_skin_sss },
      { "UpgradeReflections", "Upgraded Reflections", "Improves screen-space reflections and mip filtering so characters and sunlit rooms reflect cleanly on linoleum floors and water instead of turning into dark smudges.", &PostUpgrades::upgrade_reflections },
      { "UpgradeWater", "Upgraded Water", "Adds layered animated ripples, shallow-edge clarity and soft sunlit sheen to water while preserving the pastel blue and lavender art direction.", &PostUpgrades::upgrade_water },
      { "AlwaysAnimateWater", "Always Animate Water", "Keeps pool, river, and stream water continuously animated across cutscene camera shots where the game freezes water scroll.", &PostUpgrades::always_animate_water },
      { "FullResFreezeFrames", "Full-Resolution Freeze Frames", "Upgrades low-resolution (960x540) cutscene freeze-frame effects and school room-transition freeze frames to full native resolution with HDR highlights.", &FreezeFrame::enabled },
      { "CameraFadeSphere", "Per-Pixel Camera Fade Sphere", "Replaces whole-object camera popping/fading on stage & grass geometry with a smooth 3D per-pixel dissolve around the camera lens (near plane to ~80 cm) without affecting characters, water, or forward glass.", &Shadows::camera_fade_sphere },
      { "ExtendedViewDistance", "Extended View Distance (No Mountain Clip)", "Extends the camera far clip plane (up to 4 km) so distant mountains and skyline vistas on the rooftop and outdoors never clip out.", &CameraTools::extended_far_clip },
      { "BattleDepthPrecision", "Battle Depth Precision (Near Plane)", "Moves the near plane of the battle camera out while nothing is close to it, which reduces flickering between surfaces in the background.", &DepthPrecision::enabled },
      { "VolumetricFog", "Volumetric Fog", "Replaces the sharp distance fog cutoff line with a C2-smooth onset and adds half-res shadow-marched volumetric sunbeams and shadowed atmospheric haze.", &VolumetricFog::enabled },
   };
}

struct GameDeviceDataBlueReflection final : public GameDeviceData
{
   OpaqueAlpha::BlendStates opaque_alpha_blend_states;
   UnormRange::DeviceState unorm_range_state;
   HDROutput::DeviceState hdr_output_state;
   DepthOfField::DeviceState depth_of_field_state;
   CutsceneFocus::DeviceState cutscene_focus_state;
   Clouds::DeviceState clouds_state;
   Bloom::DeviceState bloom_state;
   Shadows::DeviceState shadows_state;
   VolumetricFog::DeviceState volumetric_fog_state;
   AmbientOcclusion::DeviceState ambient_occlusion_state;
   RenderScale::DeviceState render_scale_state;
   DLAA::DeviceState dlaa_state;
   LightShafts::DeviceState light_shafts_state;
   CharacterShading::DeviceState character_shading_state;
   VideoHDR::DeviceState video_hdr_state;
   PostUpgrades::DeviceState post_upgrades_state;
   SamplerUpgrades::DeviceState sampler_upgrades_state;
   DXRPasses::DeviceState dxr_state;
   VfxLights::DeviceState vfx_lights_state;
   UIPolish::DeviceState ui_polish_state;
   bool post_composite_drawn = false;
   bool dxr_gi_latched_frame = false;
   bool dxr_gi_active_frame = false;
   std::atomic<bool> seen_deferred_context = false;
   std::atomic<bool> hud_frame_ended = false;
};

namespace
{
   inline bool IsBackBufferTarget(ID3D11DeviceContext* context, DeviceData& device_data, DrawTargets& targets)
   {
      targets.Load(context);
      if (!targets.resources[0]) return false;
      const std::shared_lock lock(device_data.mutex);
      return device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(targets.resources[0].get()));
   }

   // For the frame generation: the copy to the screen once more, but without the interface
   inline void DrawCleanCopy(ID3D11DeviceContext* context, DeviceData& device_data, HDROutput::DeviceState& hdr_state, const std::function<void()>& original_draw)
   {
      com_ptr<ID3D11ShaderResourceView> srv;
      context->PSGetShaderResources(0, 1, &srv);
      if (!srv || HDROutput::IsBlending(context)) return;
      com_ptr<ID3D11Resource> source;
      srv->GetResource(&source);
      const auto& scene = DebugTools::CleanScene();
      const bool has_clean = scene.captured_this_frame && scene.srv && scene.source == source.get();
      auto* const slot = HDROutput::FindSlot(hdr_state, has_clean ? scene.tex.get() : source.get());
      const com_ptr<ID3D11PixelShader> with_highlights = slot && slot->texture.srv ? FindPixelShader(device_data, CompileTimeStringHash("BR HDR Copy")) : nullptr;
      FrameGeneration::DrawClean(context, has_clean ? scene.srv.get() : nullptr, with_highlights ? slot->texture.srv.get() : nullptr, with_highlights.get(), original_draw);
   }

   inline void OnEndOfFrameCopy(ID3D11Device* device, ID3D11DeviceContext* context, DeviceData& device_data, GameDeviceDataBlueReflection& game_device_data, DrawTargets& targets, bool is_deferred, const std::function<void()>& original_draw)
   {
      if (!IsBackBufferTarget(context, device_data, targets)) return;
      if (FrameGeneration::IsGenerating()) DrawCleanCopy(context, device_data, game_device_data.hdr_output_state, original_draw);
      GpuProfiler::MarkD3D11(context, GpuProfiler::M11_AfterCopyToBB);
      DLAA::OnCopyToScreen(device, context, device_data, game_device_data.dlaa_state);
      if (is_deferred)
      {
         HDROutput::ResetFrameOnRecordThread(game_device_data.hdr_output_state);
         DepthOfField::ResetFrameOnRecordThread(game_device_data.depth_of_field_state);
         Shadows::ResetFrameOnRecordThread(game_device_data.shadows_state);
         VolumetricFog::ResetFrameOnRecordThread(game_device_data.volumetric_fog_state);
         AmbientOcclusion::ResetFrameOnRecordThread(game_device_data.ambient_occlusion_state);
         CharacterShading::ResetFrameOnRecordThread(game_device_data.character_shading_state);
         VideoHDR::ResetFrameOnRecordThread(game_device_data.video_hdr_state);
         DXRPasses::ResetFrameOnRecordThread(game_device_data.dxr_state);
         VfxLights::ResetFrameOnRecordThread(game_device_data.vfx_lights_state);
         FreezeFrame::ResetFrameOnRecordThread();
         game_device_data.hud_frame_ended.store(true, std::memory_order_release);
      }
   }

   inline void OnExecuteSecondaryCommandListEvent(reshade::api::command_list* cmd_list, reshade::api::command_list* secondary_cmd_list)
   {
      if (!cmd_list || !secondary_cmd_list) return;
      reshade::api::device* const rdev = cmd_list->get_device();
      if (!rdev || rdev->get_api() != reshade::api::device_api::d3d11) return;
      DeviceData* const device_data = rdev->get_private_data<DeviceData>();
      if (!device_data || !device_data->game) return;
      auto& game_device_data = *static_cast<GameDeviceDataBlueReflection*>(device_data->game);
      com_ptr<ID3D11DeviceContext> imm_ctx;
      if (SUCCEEDED(reinterpret_cast<ID3D11DeviceChild*>(cmd_list->get_native())->QueryInterface(&imm_ctx)) && imm_ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         GpuProfiler::BeginFrameD3D11(reinterpret_cast<ID3D11Device*>(rdev->get_native()), imm_ctx.get());
      }
      DXRPasses::OnExecuteSecondaryCommandList(cmd_list, secondary_cmd_list, *device_data, game_device_data.dxr_state, game_device_data.dlaa_state);
      DLAA::OnExecuteSecondaryCommandList(cmd_list, secondary_cmd_list, *device_data, game_device_data.dlaa_state);
      if (ramp_upgrades && imm_ctx)
      {
         RampUpgrade::ProcessPending(reinterpret_cast<ID3D11Device*>(rdev->get_native()), imm_ctx.get());
      }
   }

   // For the depth buffer of the upscale modes. Registered after Luma's own handlers
   inline void OnBindTargetsEvent(reshade::api::command_list* cmd_list, uint32_t count, const reshade::api::resource_view* rtvs, reshade::api::resource_view dsv)
   {
      if (!RenderScale::IsActive() || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11) return;
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (device_data && device_data->game) RenderScale::OnBindTargets(cmd_list, count, rtvs, dsv, *device_data, static_cast<GameDeviceDataBlueReflection*>(device_data->game)->render_scale_state);
   }

   inline bool OnClearDepthEvent(reshade::api::command_list* cmd_list, reshade::api::resource_view dsv, const float* depth, const uint8_t* stencil, uint32_t, const reshade::api::rect*)
   {
      if (!RenderScale::IsActive() || cmd_list->get_device()->get_api() != reshade::api::device_api::d3d11) return false;
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (device_data && device_data->game) RenderScale::OnClearDepth(reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native()), reinterpret_cast<ID3D11DepthStencilView*>(dsv.handle), depth, stencil, static_cast<GameDeviceDataBlueReflection*>(device_data->game)->render_scale_state);
      return false;
   }

   inline void OnDestroySwapchainEvent(reshade::api::swapchain* swapchain, bool resize)
   {
      if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d11) return;
      FramePacing::OnDestroySwapchain(swapchain, resize);
      DeviceData* const device_data = swapchain->get_device()->get_private_data<DeviceData>();
      if (!device_data || !device_data->game) return;
      // "ResizeBuffers()" fails while a list of commands still refers to a back buffer
      auto& game_device_data = *static_cast<GameDeviceDataBlueReflection*>(device_data->game);
      const bool dlaa_dropped = DLAA::ClearPendingJobs(game_device_data.dlaa_state);
      const bool dxr_dropped = DXRPasses::ClearPendingJobs(game_device_data.dxr_state);
      if ((dlaa_dropped || dxr_dropped) && device_data->primary_command_list) device_data->primary_command_list->Flush(); // D3D11 only really destroys them then
   }

   // The other threads are gone, maybe while they held a lock or used the graphics card
   inline bool IsProcessShuttingDown()
   {
      using Function = BOOLEAN(NTAPI*)();
      const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
      const auto function = ntdll ? reinterpret_cast<Function>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")) : nullptr;
      return function && function();
   }

   inline bool OnSetFullscreenStateEvent(reshade::api::swapchain* swapchain, bool fullscreen, void*)
   {
      if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d11) return false;
      WindowFix::OnSetFullscreenState(swapchain, fullscreen);
      return false;
   }

   inline void OnMapBufferRegionEvent(reshade::api::device* device, reshade::api::resource resource, uint64_t, uint64_t, reshade::api::map_access access, void**)
   {
      if (!device || device->get_api() != reshade::api::device_api::d3d11) return;
      FramePacing::OnMapResource(resource, false, access);
      if (!OpaqueAlpha::enabled) return;
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game) return;
      DLAA::OnMapBufferRegion(resource, access, static_cast<GameDeviceDataBlueReflection*>(device_data->game)->dlaa_state);
   }

   inline void OnMapTextureRegionEvent(reshade::api::device* device, reshade::api::resource resource, uint32_t, const reshade::api::subresource_box*, reshade::api::map_access access, reshade::api::subresource_data*)
   {
      if (!device || device->get_api() != reshade::api::device_api::d3d11) return;
      FramePacing::OnMapResource(resource, true, access);
      if (ramp_upgrades && access != reshade::api::map_access::read_only)
         RampUpgrade::OnTextureModified(resource);
   }

   inline bool OnUpdateTextureRegionEvent(reshade::api::device* device, const reshade::api::subresource_data&, reshade::api::resource dest, uint32_t, const reshade::api::subresource_box*)
   {
      if (ramp_upgrades && device && device->get_api() == reshade::api::device_api::d3d11)
         RampUpgrade::OnTextureModified(dest);
      return false;
   }

   inline bool OnUpdateTextureRegionCommandEvent(reshade::api::command_list* cmd_list, const reshade::api::subresource_data&, reshade::api::resource dest, uint32_t, const reshade::api::subresource_box*)
   {
      if (ramp_upgrades && cmd_list && cmd_list->get_device() && cmd_list->get_device()->get_api() == reshade::api::device_api::d3d11)
         RampUpgrade::OnTextureModified(dest);
      return false;
   }

   inline void OnAutoplayHudOverlay(reshade::api::effect_runtime* runtime)
   {
      QoLTools::autoplay_button_family = ControllerPrompts::GetActiveFamily();
      QoLTools::DrawAutoplayIndicator(DebugTools::hide_hud, runtime);
      QoLTools::DrawBattleSpeedIndicator(DebugTools::hide_hud, runtime);
      if (DeviceData* const device_data = runtime->get_device()->get_private_data<DeviceData>()) NativeSettingsUI::DrawOverlay(runtime, *device_data);
   }

   // What the LUMA tab of the game's Settings menu needs from here. All of it is called on the thread that presents, without locks
   NativeSettingsUI::Callbacks MakeNativeSettingsCallbacks()
   {
      NativeSettingsUI::Callbacks callbacks;
      callbacks.buffer_upgrades = [] { return buffer_upgrades; };
      callbacks.dxr_ready = [](const DeviceData& device_data)
      {
         const auto* const gdd = static_cast<const GameDeviceDataBlueReflection*>(device_data.game);
         return gdd && gdd->dxr_state.dev.ready && gdd->dxr_state.pipelines_loaded;
      };
#if ENABLE_SR
      callbacks.sr_problem = [](const DeviceData& device_data) -> const char*
      {
         const auto* const gdd = static_cast<const GameDeviceDataBlueReflection*>(device_data.game);
         return device_data.sr_implementations_instances.empty() ? "No Super Resolution available."
            : device_data.sr_type == SR::Type::None ? "Needs Super Resolution, which is off."
            : gdd && gdd->dlaa_state.disabled_after_failures ? "Disabled after Super Resolution failures."
            : nullptr;
      };
      callbacks.get_sr = [](const DeviceData&) { return int(sr_user_type); };
      static constexpr auto get_sr_type = [](const DeviceData& device_data, int user_type)
      {
         switch (SR::UserType(user_type))
         {
         case SR::UserType::Auto: return SR::GetAutoType(device_data.sr_implementations_instances);
         case SR::UserType::DLSS: return SR::Type::DLSS;
         case SR::UserType::FSR_3: return SR::Type::FSR;
         case SR::UserType::FSR_4: return SR::Type::FSR_4;
         case SR::UserType::XeSS: return SR::Type::XeSS;
         default: return SR::Type::None;
         }
      };
      callbacks.sr_available = [](const DeviceData& device_data, int user_type)
      {
         return SR::UserType(user_type) == SR::UserType::None || device_data.sr_implementations_instances.contains(get_sr_type(device_data, user_type));
      };
      callbacks.set_sr = [](DeviceData& device_data, int user_type) // As the "Super Resolution" combo box in "core.hpp"
      {
         sr_user_type = SR::UserType(user_type);
         reshade::set_config_value(nullptr, NAME, "SRUserType", user_type);
         const SR::Type sr_type = get_sr_type(device_data, user_type);
         if (device_data.sr_type == sr_type) return;
         if (auto* const instance = device_data.GetSRInstanceData()) sr_implementations[device_data.sr_type]->ReleaseResources(instance);
         device_data.sr_type = sr_type;
         device_data.sr_suppressed = false;
         if (sr_type != SR::Type::None) return;
         if (RenderScale::chosen != RenderScale::Native)
         {
            RenderScale::chosen = RenderScale::Native;
            reshade::set_config_value(nullptr, NAME, "UpscaleMode", RenderScale::chosen);
         }
         device_data.sr_output_color = nullptr;
         device_data.sr_exposure = nullptr;
         device_data.sr_render_resolution_scale = 1.f;
         device_data.sr_scene_exposure = 1.f;
         device_data.sr_scene_pre_exposure = 1.f;
         game->CleanExtraSRResources(device_data);
      };
#endif
      callbacks.set_display_mode = [](DeviceData& device_data, DisplayModeType display_mode, bool enable_hdr_on_display) // As "ChangeDisplayMode()" in "core.hpp"
      {
         reshade::set_config_value(nullptr, NAME, "DisplayMode", int(display_mode));
         cb_luma_global_settings.DisplayMode = display_mode;
         OnDisplayModeChanged();
         const bool hdr = display_mode >= DisplayModeType::HDR;
         if (hdr && enable_hdr_on_display)
         {
            Display::SetHDREnabled(game_window);
            bool supported = false;
            Display::IsHDRSupportedAndEnabled(game_window, supported, hdr_enabled_display, device_data.GetMainNativeSwapchain().get());
         }
#if ENABLE_NVAPI
         Display::NVAPI::UpdateHDR10Plus(game_window, hdr_enabled_display, hdr);
#endif
         auto& settings = cb_luma_global_settings;
         if (!hdr)
         {
            settings.ScenePeakWhite = settings.ScenePaperWhite = settings.UIPaperWhite = srgb_white_level;
            return;
         }
         if (!reshade::get_config_value(nullptr, NAME, "ScenePeakWhite", settings.ScenePeakWhite) || settings.ScenePeakWhite <= 0.f) settings.ScenePeakWhite = device_data.default_user_peak_white;
         if (!reshade::get_config_value(nullptr, NAME, "ScenePaperWhite", settings.ScenePaperWhite)) settings.ScenePaperWhite = default_paper_white;
         if (!reshade::get_config_value(nullptr, NAME, "UIPaperWhite", settings.UIPaperWhite)) settings.UIPaperWhite = default_paper_white;
      };
      return callbacks;
   }
}

class BlueReflection final : public Game
{
public:
   void OnInit(bool async) override
   {
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0'); // The final composite writes gamma encoded values through a plain UNORM view (captured)
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('0');
      use_os_reference_white_level = allow_os_reference_white_level = false; // Never change the brightness of the desktop

      // The game only uses slots 0 and 1
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;

      HDROutput::RegisterShaders();
      FrameGeneration::RegisterShaders();
      OpaqueAlpha::on_clear_rtv = [](ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Resource* res)
      {
         HDROutput::OnClearRenderTargetView(device, ctx, res);
         FreezeFrame::OnClearTarget(res);
      };
      LightShafts::RegisterShaders();
      DepthOfField::RegisterShaders();
      CutsceneFocus::RegisterShaders();
      Clouds::RegisterShaders();
      Bloom::RegisterShaders();
      Shadows::RegisterShaders();
      VolumetricFog::RegisterShaders();
      AmbientOcclusion::RegisterShaders();
      CharacterShading::RegisterShaders();
      VideoHDR::RegisterShaders();
      RenderScale::RegisterShaders();
      DLAA::RegisterShaders();
      PostUpgrades::RegisterShaders();
      DXRPasses::RegisterShaders();
      VfxLights::RegisterShaders();
      UIPolish::RegisterShaders();
      FramePacing::EnsureTimerResolution();
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new GameDeviceDataBlueReflection;
      FrameGeneration::OnCreateDevice(native_device);
      ClothFix::Install();
      FocusFix::Install();
      UIPolish::InstallHooks();
#if ENABLE_SR
      RenderScale::OnCreateDevice(buffer_upgrades && sr_user_type != SR::UserType::None);
#endif
   }

   // Called once per device, from "destroy_device", without any of Luma's locks. Luma's data of the device still exists, as everything that is released here reports back to it
   void OnDestroyDeviceData(DeviceData& device_data) override
   {
      auto* const game_device_data = static_cast<GameDeviceDataBlueReflection*>(device_data.game);
      if (!game_device_data || IsProcessShuttingDown()) return; // Windows frees it all at that point

      // First what is shared by all devices, but belongs to this one. The first two also let go of their HDR sidecars, which are in the device's data
      if (ID3D11Device* const device = device_data.native_device)
      {
         FrameGeneration::OnDestroyDevice(device);
         FreezeFrame::OnDestroyDevice(device);
         DebugTools::OnDestroyDevice(device);
         NativeSettingsUI::OnDestroyDevice(device);
         ControllerPrompts::OnDestroyDevice(device);
         RampUpgrade::OnDestroyDevice(device);
         DepthPrecision::OnDestroyDevice();
         DXRPasses::DeviceState& dxr_state = game_device_data->dxr_state;
         dxr_state.StopAsyncInit(); // Its thread writes to "dev", which is used below
         const auto& profiler = GpuProfiler::Get();
         if (profiler.dev11 == device || (dxr_state.dev.dev12 && profiler.dev12 == dxr_state.dev.dev12.Get()))
         {
            {
               const std::lock_guard lock(dxr_state.exec_mutex);
               dxr_state.dev.FlushGPU(); // It might still write timestamps
            }
            GpuProfiler::Shutdown();
         }
#if DEVELOPMENT
         DrawProfiler::Shutdown();
#endif
      }

      device_data.game = nullptr; // Before the delete: the events that it causes check for this
      delete game_device_data;
   }

   void OnInitSwapchain(reshade::api::swapchain* swapchain) override
   {
      WindowFix::OnInitSwapchain(swapchain);
      FocusFix::OnInitSwapchain(swapchain);
      FramePacing::OnInitSwapchain(swapchain);
   }

   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (buffer_upgrades)
      {
         CharacterShading::OnShader(uint32_t(shader_hash), type, code, size, shader_object, shader_object_size);
         if (type == reshade::api::pipeline_subobject_type::vertex_shader)
         {
            DLAA::OnVertexShader(uint32_t(shader_hash), shader_object, shader_object_size);
            Shadows::OnVertexShader(uint32_t(shader_hash), shader_object, shader_object_size);
         }
         else if (type == reshade::api::pipeline_subobject_type::pixel_shader)
         {
            Shadows::OnShader(uint32_t(shader_hash), code, size, shader_object, shader_object_size);
            VfxLights::OnShader(uint32_t(shader_hash), shader_object, shader_object_size);
            DepthOfField::OnShader(uint32_t(shader_hash), code, size, shader_object, shader_object_size);
         }
      }
      if (!buffer_upgrades || type != reshade::api::pipeline_subobject_type::pixel_shader) return nullptr;
      UnormRange::OnShader(uint32_t(shader_hash), code, size, shader_object, shader_object_size);
      if (!SaturateOutput::IsTarget(uint32_t(shader_hash))) return nullptr;
      auto patched = std::make_unique<std::byte[]>(size);
      std::memcpy(patched.get(), code, size);
      const bool success = SaturateOutput::Patch(reinterpret_cast<uint32_t*>(patched.get()), size / sizeof(uint32_t));
      char message[96];
      snprintf(message, sizeof(message), "Blue Reflection: reflections shader 0x%08X %s", uint32_t(shader_hash), success ? "limited to the original range" : "could NOT be patched");
      reshade::log::message(success ? reshade::log::level::info : reshade::log::level::error, message);
      if (!success) return nullptr;
      SaturateOutput::patched_count++;
      return patched;
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      const bool compute = (stages & reshade::api::shader_stage::compute) != 0;
      const uint32_t shader_hash = compute ? uint32_t(original_shader_hashes.compute_shaders[0]) : uint32_t(original_shader_hashes.pixel_shaders[0]);
      auto& game_device_data = *static_cast<GameDeviceDataBlueReflection*>(device_data.game);
#if DEVELOPMENT
      DrawProfiler::Stamp(native_device_context, nullptr, shader_hash, compute ? 0u : uint32_t(original_shader_hashes.vertex_shaders[0]), last_draw_dispatch_data.indexed ? last_draw_dispatch_data.index_count : last_draw_dispatch_data.vertex_count, last_draw_dispatch_data.instance_count, compute ? last_draw_dispatch_data.dispatch_count.x * last_draw_dispatch_data.dispatch_count.y * last_draw_dispatch_data.dispatch_count.z : 0u);
#endif
      const bool is_deferred = native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE;
      if (is_deferred && !game_device_data.seen_deferred_context.load(std::memory_order_relaxed))
         game_device_data.seen_deferred_context.store(true, std::memory_order_release);
      if (game_device_data.hud_frame_ended.exchange(false, std::memory_order_acq_rel))
      {
         game_device_data.post_composite_drawn = false;
         game_device_data.dxr_gi_latched_frame = false;
         RenderScale::ResetFrame(game_device_data.render_scale_state);
         DebugTools::ResetFrameOnRecordThread();
         GpuProfiler::ResetRecordFrame();
      }
      SamplerUpgrades::OnDraw(native_device_context, game_device_data.sampler_upgrades_state, shader_hash, !compute && original_draw_dispatch_func, game_device_data.post_composite_drawn); // Before any pass of ours
      Shadows::OnDraw(native_device_context, game_device_data.shadows_state, shader_hash, compute); // Before anything reads the shadow maps
      CharacterShading::BlendLines(native_device_context, device_data, game_device_data.character_shading_state, shader_hash, compute, CutsceneFocus::GetNearBlurNdcZ());
      const uint3& vfx_groups = last_draw_dispatch_data.dispatch_count;
      VfxLights::OnDraw(native_device, native_device_context, device_data, game_device_data.vfx_lights_state, shader_hash, compute, compute ? vfx_groups.x * vfx_groups.y * vfx_groups.z : 0u, original_draw_dispatch_func);

#if DEVELOPMENT
      BufferReport::OnPass(native_device_context, device_data, shader_hash, compute);
      if (FrameSnapshot::IsRecording()) SamplerUpgrades::EndBatch(native_device_context, game_device_data.sampler_upgrades_state); // It writes down the samplers of the game
      FrameSnapshot::OnPass(native_device, native_device_context, shader_hash, compute);
#endif

      if (ramp_upgrades && !compute)
      {
         RampUpgrade::OnDraw(native_device, native_device_context, shader_hash);
      }

      if (original_shader_hashes.Contains(shader_hashes_final_composite))
      {
         device_data.has_drawn_main_post_processing = true;
         game_device_data.post_composite_drawn = true;
         DebugTools::OnCompositeDrawn();
      }
      else if (!compute && shader_hash == 0x5548DA00u)
      {
         // SBG composite + tonemap (PostEffectSimHDRAndDOF_sbg): mark post_composite_drawn ONLY
         // for HUD/sampler gating without feeding SDR-only SBG output into HDR highlights.
         game_device_data.post_composite_drawn = true;
      }

      if (!compute && DebugTools::ShouldSkipHud(native_device, native_device_context, shader_hash, game_device_data.post_composite_drawn, uint32_t(original_shader_hashes.vertex_shaders[0]), last_draw_dispatch_data.vertex_count, last_draw_dispatch_data.index_count, last_draw_dispatch_data.first_vertex, last_draw_dispatch_data.indexed))
         return DrawOrDispatchOverrideType::Skip;

      auto latch_dxr_gi = [&]() -> bool
      {
         if (!game_device_data.dxr_gi_latched_frame)
         {
            game_device_data.dxr_gi_active_frame = DXRPasses::IsGIActive(game_device_data.dxr_state);
            game_device_data.dxr_gi_latched_frame = true;
         }
         return game_device_data.dxr_gi_active_frame;
      };
      if (compute)
      {
         if (OpaqueAlpha::enabled && AmbientOcclusion::ShouldSkipCompute(device_data, game_device_data.ambient_occlusion_state, shader_hash, latch_dxr_gi()))
            return DrawOrDispatchOverrideType::Skip;
         return DrawOrDispatchOverrideType::None;
      }
      if (!original_draw_dispatch_func) return DrawOrDispatchOverrideType::None;
#if DEVELOPMENT
      const bool keep_dead_passes = FrameSnapshot::IsRecording(); // The offline tests read what they make
#else
      constexpr bool keep_dead_passes = false;
#endif
      const bool dxr_merge = DXRPasses::rt_reflections && game_device_data.dxr_state.valid_refl.load(std::memory_order_acquire);
      if (OpaqueAlpha::enabled && PostUpgrades::SkipDeadPass(native_device_context, device_data, game_device_data.post_upgrades_state, shader_hash, dxr_merge && !keep_dead_passes, DXRPasses::WillReplaceReflections(game_device_data.dxr_state) && !keep_dead_passes))
         return DrawOrDispatchOverrideType::Skip;
      if (is_custom_pass && !updated_cbuffers) // Luma skips this for the draws that we do ourselves
      {
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData);
         updated_cbuffers = true;
      }
      if (shader_hash == DepthOfField::amount_hash) game_device_data.depth_of_field_state.has_amount = true;
      if (OpaqueAlpha::enabled && DepthOfField::ShouldSkipDeadPost(native_device_context, device_data, game_device_data.depth_of_field_state, shader_hash))
         return DrawOrDispatchOverrideType::Skip;
      if (shader_hash == DepthOfField::translucent_cloth_hash || shader_hash == DepthOfField::common_effect_hash) DepthOfField::MarkCommon(game_device_data.depth_of_field_state);
      const auto& dlaa_frame = game_device_data.dlaa_state;
      const RenderScale::Scope render_scale(native_device, native_device_context, device_data, game_device_data.render_scale_state, shader_hash, dlaa_frame.jitter ? dlaa_frame.jitter_x : 0.f, dlaa_frame.jitter ? dlaa_frame.jitter_y : 0.f); // Before all that read the scene
      const DepthOfField::Scope depth_of_field(native_device, native_device_context, device_data, game_device_data.depth_of_field_state, is_custom_pass && shader_hash == HDROutput::composite_hash);
      if (shader_hash == Shadows::mask_hash) CutsceneFocus::FindCharacters(native_device, native_device_context, device_data, game_device_data.cutscene_focus_state, game_device_data.shadows_state);
      const DepthOfField::AmountScope adaptive_dof(native_device, native_device_context, device_data, game_device_data.depth_of_field_state, shader_hash, game_device_data.shadows_state.camera_pitch_down, game_device_data.shadows_state.has_camera_pitch, CameraTools::in_cutscene_last.load(std::memory_order_relaxed) || CutsceneFocus::IsEventActive());
      const DLAA::Scope dlaa(native_device, native_device_context, device_data, game_device_data.dlaa_state, uint32_t(original_shader_hashes.vertex_shaders[0]), last_draw_dispatch_data, original_draw_dispatch_func); // Before the outlines: they are drawn twice, and both have to move
      float dl_jx = 0.f, dl_jy = 0.f;
      DLAA::CurrentJitter(device_data, game_device_data.dlaa_state, dl_jx, dl_jy);
      const bool hair_will_swap = CharacterShading::limit_hair_glints && CharacterShading::IsHair(shader_hash)
         && CharacterShading::GetHairShadowPixelShader(native_device, game_device_data.character_shading_state, shader_hash) != nullptr;
      const Shadows::ForwardScope forward_shadow(native_device, native_device_context, game_device_data.shadows_state, shader_hash, hair_will_swap, CameraTools::live_cam_dist.load(std::memory_order_relaxed));
      const Shadows::GBufferFadeScope gbuf_fade(native_device, native_device_context, game_device_data.shadows_state, shader_hash, dl_jx, dl_jy, CameraTools::live_vfov_rad.load(std::memory_order_relaxed), CameraTools::zoom_scale, CameraTools::in_cutscene_last.load(std::memory_order_relaxed) && !CameraTools::free_cam);
      const GpuProfiler::ScopeD3D11 prof_comp(native_device_context, shader_hash == HDROutput::composite_hash, GpuProfiler::M11_CompStart, GpuProfiler::M11_CompEnd);
      const SamplerUpgrades::Scope sampler_upgrades(native_device, native_device_context, game_device_data.sampler_upgrades_state, shader_hash, game_device_data.post_composite_drawn, true);
      const DebugTools::MenuBackdropScope menu_backdrop(native_device, native_device_context, shader_hash, game_device_data.post_composite_drawn);
      const FreezeFrame::Scope freeze_frame(native_device, native_device_context, device_data, shader_hash);
      const ControllerPrompts::DrawScope controller_prompts(native_device, native_device_context, shader_hash);
      const UIPolish::DrawScope ui_polish(native_device, native_device_context, device_data, game_device_data.ui_polish_state, shader_hash);
      const CharacterShading::Scope character(native_device, native_device_context, device_data, game_device_data.character_shading_state, original_shader_hashes, original_draw_dispatch_func, forward_shadow.context != nullptr, dl_jx, dl_jy);
      const VfxLights::DrawScope vfx_lights(native_device, native_device_context, device_data, game_device_data.vfx_lights_state, shader_hash, uint32_t(original_shader_hashes.vertex_shaders[0]));
      dlaa.Capture(); // After CharacterShading::Scope so DLAA Stream-Out captures the exact patched/tapered/widened outline VS positions
      const auto& dlaa_cap = game_device_data.dlaa_state.last_capture;
      const DXRPasses::SharedSO shared_so = { dlaa_cap.buffer, dlaa_cap.first, dlaa_cap.count, dlaa_cap.vs_hash };
      DXRPasses::OnGeometryDraw(native_device, native_device_context, game_device_data.dxr_state, uint32_t(original_shader_hashes.vertex_shaders[0]), shader_hash, last_draw_dispatch_data, original_draw_dispatch_func, shared_so.buffer ? &shared_so : nullptr, &game_device_data.dlaa_state);
      if (OpaqueAlpha::enabled)
      {
         DrawTargets draw_targets;
         if (shader_hash == DLAA::scene_hash && (DLAA::IsEnabled() || DXRPasses::AnyEnabled()))
         {
            if (!OpaqueAlpha::Draw(native_device, native_device_context, device_data, game_device_data.opaque_alpha_blend_states, original_draw_dispatch_func, &draw_targets))
               (*original_draw_dispatch_func)();
            if (DXRPasses::AnyEnabled())
               DXRPasses::OnPostVfxScene(native_device_context, game_device_data.dxr_state);
            if (DLAA::IsEnabled())
               DLAA::Run(native_device, native_device_context, device_data, game_device_data.dlaa_state, DXRPasses::GetGIDynSRV(game_device_data.dxr_state));
            else
               GpuProfiler::MarkD3D11(native_device_context, GpuProfiler::M11_PostFxStart);
            return DrawOrDispatchOverrideType::Replaced;
         }
         if (shader_hash == DepthOfField::amount_hash && DLAA::IsScheduled(device_data, game_device_data.dlaa_state))
         {
            if (!OpaqueAlpha::Draw(native_device, native_device_context, device_data, game_device_data.opaque_alpha_blend_states, original_draw_dispatch_func, &draw_targets))
               (*original_draw_dispatch_func)();
            DLAA::SteadyFocus(native_device, native_device_context, device_data, game_device_data.dlaa_state, DepthOfField::enabled ? DepthOfField::size : 1.f);
            return DrawOrDispatchOverrideType::Replaced;
         }
         if (shader_hash == 0x48DAFA39u) game_device_data.dxr_state.seen_water_gb_this_frame = true;
         if (shader_hash == PostUpgrades::water_light_hash && DXRPasses::AnyEnabled())
            DXRPasses::OnWaterGBuffer(native_device_context, device_data, game_device_data.dxr_state, game_device_data.ambient_occlusion_state);
         if (shader_hash == PostUpgrades::rlr_trace_hash && DXRPasses::AnyEnabled())
         {
            if (DXRPasses::OnReflections(native_device, native_device_context, device_data, game_device_data.dxr_state, game_device_data.dlaa_state, original_draw_dispatch_func))
               return DrawOrDispatchOverrideType::Replaced;
         }
         if (shader_hash == PostUpgrades::mrlr_merge_hash)
            Shadows::CaptureMrlr(native_device_context, game_device_data.shadows_state);
         const bool dxr_refl_valid = DXRPasses::rt_reflections && game_device_data.dxr_state.valid_refl.load(std::memory_order_acquire);
         const PostUpgrades::Scope post_upgrades(native_device, native_device_context, device_data, game_device_data.post_upgrades_state, shader_hash, dl_jx, dl_jy, dxr_refl_valid, uint32_t(original_shader_hashes.vertex_shaders[0]));
         const VideoHDR::Scope video(native_device, native_device_context, device_data, game_device_data.video_hdr_state, game_device_data.hdr_output_state, shader_hash, original_draw_dispatch_func);
         const bool dlaa_jittered = DLAA::IsScheduled(device_data, game_device_data.dlaa_state) && game_device_data.dlaa_state.jitter;
         const float depth_jx = dlaa_jittered ? game_device_data.dlaa_state.jitter_x : 0.f;
         const float depth_jy = dlaa_jittered ? game_device_data.dlaa_state.jitter_y : 0.f;
         const LightShafts::Scope light_shafts(native_device, native_device_context, device_data, game_device_data.light_shafts_state, shader_hash, depth_jx, depth_jy);
         if (shader_hash == Clouds::height_hash && Clouds::Remember(native_device, native_device_context, device_data, game_device_data.clouds_state))
            return DrawOrDispatchOverrideType::Skip;
         const Clouds::Scope clouds(native_device_context, device_data, game_device_data.clouds_state, shader_hash);
         const Shadows::CasterScope caster(native_device, native_device_context, game_device_data.shadows_state, shader_hash, uint32_t(original_shader_hashes.vertex_shaders[0]), original_draw_dispatch_func);
         if (caster.context != nullptr || shader_hash == 0xC5461D91u) GpuProfiler::MarkShadowCaster(native_device_context);
         if (caster.replaced) return DrawOrDispatchOverrideType::Replaced; // Drawn into the sheet, and nothing reads the game's own map
         if (shader_hash == 0x2E6CAA73u || shader_hash == Shadows::mask_hash || shader_hash == AmbientOcclusion::lighting_hash)
            GpuProfiler::MarkShadowCastersEnd(native_device_context);
         if (shader_hash == Shadows::mask_hash)
         {
            DepthPrecision::OnShadowMask(native_device, native_device_context);
            const bool drawn = Shadows::DrawMask(native_device, native_device_context, device_data, game_device_data.shadows_state, original_draw_dispatch_func, dl_jx, dl_jy);
            (drawn ? Shadows::masks : Shadows::kept_masks)++;
            if (drawn) return DrawOrDispatchOverrideType::Replaced;
         }
         if (shader_hash == DepthOfField::translucent_cloth_hash)
         {
            std::function<void()> alpha_safe_draw = [&]
            {
               if (!OpaqueAlpha::Draw(native_device, native_device_context, device_data, game_device_data.opaque_alpha_blend_states, original_draw_dispatch_func, &draw_targets))
                  (*original_draw_dispatch_func)();
            };
            if (DepthOfField::DrawTranslucent(native_device, native_device_context, game_device_data.depth_of_field_state, shader_hash, forward_shadow.context != nullptr, &alpha_safe_draw, CutsceneFocus::GetNearBlurNdcZ()))
               return DrawOrDispatchOverrideType::Replaced;
         }
         if (DepthOfField::enabled && CharacterShading::IsHair(shader_hash))
         {
            std::function<void()> alpha_safe_draw = [&]
            {
               if (!OpaqueAlpha::Draw(native_device, native_device_context, device_data, game_device_data.opaque_alpha_blend_states, original_draw_dispatch_func, &draw_targets))
                  (*original_draw_dispatch_func)();
            };
            if (CharacterShading::DrawHairSplit(native_device, native_device_context, game_device_data.character_shading_state, shader_hash, forward_shadow.context != nullptr, &alpha_safe_draw, CutsceneFocus::GetNearBlurNdcZ()))
               return DrawOrDispatchOverrideType::Replaced;
         }
         const Bloom::Scope bloom(native_device, native_device_context, device_data, game_device_data.bloom_state, shader_hash, DXRPasses::GetRoomKeySRV(game_device_data.dxr_state));
         if (shader_hash == AmbientOcclusion::lighting_hash)
            CharacterShading::CaptureProjection(native_device_context, game_device_data.character_shading_state);
         else if (shader_hash == CharacterShading::heightfog_a_hash || shader_hash == CharacterShading::heightfog_b_hash)
            CharacterShading::CaptureHeightFog(native_device_context, game_device_data.character_shading_state, shader_hash == CharacterShading::heightfog_b_hash);
         const bool dxr_gi_active = latch_dxr_gi();
         if (shader_hash == AmbientOcclusion::apply_hash && dxr_gi_active) return DrawOrDispatchOverrideType::Skip;
         if (shader_hash == AmbientOcclusion::lighting_hash && DXRPasses::AnyEnabled())
         {
            const bool dxr_sh_active = DXRPasses::IsShadowsActive(game_device_data.dxr_state);
            const bool run_contact = dxr_gi_active && AmbientOcclusion::contact_shadows;
            const bool run_ao = !dxr_gi_active;
            const bool split_overlap = run_contact || run_ao;
            DXRPasses::BeginPreLighting(native_device, native_device_context, device_data, game_device_data.dxr_state, game_device_data.ambient_occlusion_state, game_device_data.dlaa_state, dl_jx, dl_jy, split_overlap, game_device_data.shadows_state.amb_spc_scl);
            if (run_ao)
            {
               AmbientOcclusion::OnDraw(native_device, native_device_context, device_data, game_device_data.ambient_occlusion_state, shader_hash, original_draw_dispatch_func, dl_jx, dl_jy, false, !dxr_sh_active);
            }
            else if (run_contact)
            {
               // Runs concurrently on D3D11 while DXR PreLight executes on D3D12 Async Compute!
               GpuProfiler::MarkD3D11(native_device_context, GpuProfiler::M11_ContactShadowStart);
               AmbientOcclusion::Draw(native_device, native_device_context, device_data, game_device_data.ambient_occlusion_state, original_draw_dispatch_func, dl_jx, dl_jy, true, !dxr_sh_active);
               GpuProfiler::MarkD3D11(native_device_context, GpuProfiler::M11_ContactShadowEnd);
            }
            DXRPasses::EndPreLighting(native_device, native_device_context, device_data, game_device_data.dxr_state, game_device_data.ambient_occlusion_state, game_device_data.dlaa_state, dxr_gi_active);
         }
         else if (AmbientOcclusion::OnDraw(native_device, native_device_context, device_data, game_device_data.ambient_occlusion_state, shader_hash, original_draw_dispatch_func, dl_jx, dl_jy, dxr_gi_active)) return DrawOrDispatchOverrideType::Skip;
         const GpuProfiler::ScopeD3D11 prof_fog(native_device_context, VolumetricFog::enabled && shader_hash == VolumetricFog::fog_a_hash, GpuProfiler::M11_FogStart, GpuProfiler::M11_FogEnd);
         const VolumetricFog::Scope vol_fog(native_device, native_device_context, device_data, game_device_data.volumetric_fog_state, game_device_data.shadows_state, shader_hash, original_draw_dispatch_func);
         auto& hdr_state = game_device_data.hdr_output_state;
         if (HDROutput::HasGlow()) Emission::OnDraw(native_device, native_device_context, device_data, hdr_state.emission, shader_hash, original_draw_dispatch_func);
         const bool hdr_active = HDROutput::IsActive();
         if (game_device_data.post_composite_drawn)
         {
            ID3D11RenderTargetView* hdr_sidecar_rtv = nullptr;
            if (auto* const bm_slot = HDROutput::FindSlot(hdr_state, game_device_data.dlaa_state.backdrop.target_res.get()))
               hdr_sidecar_rtv = bm_slot->texture.rtv.get();
            if (DLAA::HandleBackdropMatte(native_device, native_device_context, device_data, game_device_data.dlaa_state, game_device_data.render_scale_state.depth.get(), shader_hash, true, original_draw_dispatch_func, hdr_sidecar_rtv))
               return DrawOrDispatchOverrideType::Replaced;
         }
         if (shader_hash == HDROutput::composite_hash)
         {
            if (HDROutput::DrawComposite(native_device, native_device_context, device_data, hdr_state, is_custom_pass, original_draw_dispatch_func)) return DrawOrDispatchOverrideType::Replaced;
         }
         else if (HDROutput::HasAny(hdr_state))
         {
            if (shader_hash == HDROutput::copy_hash && HDROutput::DrawCopy(native_device_context, device_data, hdr_state, original_draw_dispatch_func))
            {
               OnEndOfFrameCopy(native_device, native_device_context, device_data, game_device_data, draw_targets, is_deferred, *original_draw_dispatch_func);
               return DrawOrDispatchOverrideType::Replaced;
            }
            const auto draw_sdr = [&]
            {
               if (OpaqueAlpha::Draw(native_device, native_device_context, device_data, game_device_data.opaque_alpha_blend_states, original_draw_dispatch_func, &draw_targets)) return;
               if (UnormRange::enabled && UnormRange::Draw(native_device, native_device_context, device_data, game_device_data.unorm_range_state, shader_hash, original_draw_dispatch_func, &draw_targets, hdr_active, ui_polish.limited_ps.get())) return;
               (*original_draw_dispatch_func)();
            };
            std::function<void()> sdr_draw = std::ref(draw_sdr); // Without a copy, which would need memory for every draw
            if (HDROutput::PropagateFullscreen(native_device, native_device_context, device_data, hdr_state, shader_hash, &sdr_draw, original_draw_dispatch_func, &draw_targets))
            {
               if (shader_hash == HDROutput::copy_hash) OnEndOfFrameCopy(native_device, native_device_context, device_data, game_device_data, draw_targets, is_deferred, *original_draw_dispatch_func);
               return DrawOrDispatchOverrideType::Replaced;
            }
            if (auto* const tracked = HDROutput::GetTrackedTarget(native_device_context, hdr_state, &draw_targets))
               HDROutput::Cover(native_device, native_device_context, hdr_state, tracked, ui_polish.limited_ps ? ui_polish.limited_ps.get() : UnormRange::GetLimitedShader(native_device, game_device_data.unorm_range_state, shader_hash).get(), original_draw_dispatch_func);
         }
         if (OpaqueAlpha::Draw(native_device, native_device_context, device_data, game_device_data.opaque_alpha_blend_states, original_draw_dispatch_func, &draw_targets))
         {
            if (light_shafts.context) LightShafts::AddContrast(native_device, native_device_context, device_data, game_device_data.light_shafts_state, shader_hash, original_draw_dispatch_func, dlaa_jittered); // In the game the target of the shafts is always one of these
            if (shader_hash == HDROutput::copy_hash) OnEndOfFrameCopy(native_device, native_device_context, device_data, game_device_data, draw_targets, is_deferred, *original_draw_dispatch_func);
            return DrawOrDispatchOverrideType::Replaced;
         }
         if (UnormRange::enabled && UnormRange::Draw(native_device, native_device_context, device_data, game_device_data.unorm_range_state, shader_hash, original_draw_dispatch_func, &draw_targets, hdr_active, ui_polish.limited_ps.get()))
         {
            if (shader_hash == HDROutput::copy_hash) OnEndOfFrameCopy(native_device, native_device_context, device_data, game_device_data, draw_targets, is_deferred, *original_draw_dispatch_func);
            return DrawOrDispatchOverrideType::Replaced;
         }
         if (light_shafts.context || caster.context || clouds.context || bloom.context || video.context || post_upgrades.context || vol_fog.context || shader_hash == HDROutput::copy_hash)
         {
            (*original_draw_dispatch_func)();
            if (light_shafts.context) LightShafts::AddContrast(native_device, native_device_context, device_data, game_device_data.light_shafts_state, shader_hash, original_draw_dispatch_func, dlaa_jittered);
            if (shader_hash == HDROutput::copy_hash) OnEndOfFrameCopy(native_device, native_device_context, device_data, game_device_data, draw_targets, is_deferred, *original_draw_dispatch_func);
            return DrawOrDispatchOverrideType::Replaced;
         }
      }
      if (render_scale.context || vfx_lights.context || depth_of_field.context || adaptive_dof.context || character.context || dlaa.context || forward_shadow.context || gbuf_fade.context || sampler_upgrades.context || menu_backdrop.context || freeze_frame.context || controller_prompts.context || ui_polish.context)
      {
         (*original_draw_dispatch_func)();
         return DrawOrDispatchOverrideType::Replaced;
      }
      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = *static_cast<GameDeviceDataBlueReflection*>(device_data.game);
      com_ptr<ID3D11DeviceContext> immediate;
      native_device->GetImmediateContext(&immediate);
      if (immediate)
      {
         if (ramp_upgrades) RampUpgrade::ProcessPending(native_device, immediate.get());
         FramePacing::GetHitchCounters().ramps_rebuilt.fetch_add(RampUpgrade::TakeFrameRebuiltCount(), std::memory_order_relaxed);
         GpuProfiler::EndFrameAndHarvestD3D11(native_device, immediate.get());
#if DEVELOPMENT
         DrawProfiler::OnPresent(native_device, immediate.get());
         FramePacing::ApplyFrameLatency(native_device);
#endif
      }
      NativeSettingsUI::OnPresent();
      DebugTools::PollHotkeys();
      CameraTools::OnPresent(FramePacing::Get().raw_sync_interval.load(std::memory_order_relaxed));
      if (immediate) CutsceneFocus::PollGpuResults(immediate.get(), game_device_data.cutscene_focus_state);
      CutsceneFocus::OnPresent(CameraTools::free_cam);
      DepthPrecision::OnPresent(native_device, immediate.get(), CameraTools::extended_far_clip);
      QoLTools::suppress_hotkeys = NativeSettingsUI::IsSettingsOpen();
      QoLTools::OnPresent();
      FastLoad::OnPresent();
      VectorFonts::SetOutputSize(uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y));
      VectorFonts::OnPresent();
      PostUpgrades::OnFrameTick(game_device_data.post_upgrades_state, CameraTools::Get().last_dt);
      WindowFix::OnPresent();
      ControllerPrompts::OnPresent();
      {
         static int last_prompt_family = 0;
         const int family = ControllerPrompts::GetActiveFamily();
         if (last_prompt_family != 0 && family != last_prompt_family) VectorFonts::NotifyIconsChanged();
         last_prompt_family = family;
      }
      if (!game_device_data.seen_deferred_context.load(std::memory_order_acquire))
      {
         game_device_data.post_composite_drawn = false;
         game_device_data.dxr_gi_latched_frame = false;
         RenderScale::ResetFrame(game_device_data.render_scale_state);
         if (immediate) SamplerUpgrades::EndBatch(immediate.get(), game_device_data.sampler_upgrades_state);
         HDROutput::OnPresent(game_device_data.hdr_output_state);
         DepthOfField::OnPresent(game_device_data.depth_of_field_state);
         Shadows::OnPresent(game_device_data.shadows_state);
         VolumetricFog::OnPresent(game_device_data.volumetric_fog_state);
         AmbientOcclusion::OnPresent(game_device_data.ambient_occlusion_state);
         CharacterShading::OnPresent(game_device_data.character_shading_state);
         VideoHDR::OnPresent(game_device_data.video_hdr_state);
         VfxLights::OnPresent(game_device_data.vfx_lights_state);
         DXRPasses::ResetFrameOnRecordThread(game_device_data.dxr_state);
         FreezeFrame::ResetFrameOnRecordThread();
         DebugTools::ResetFrameOnRecordThread();
         GpuProfiler::ResetRecordFrame();
      }
      if (buffer_upgrades)
      {
         DLAA::OnPresent(native_device, device_data, game_device_data.dlaa_state);
         FrameGeneration::Update(game_window, NativeSettingsUI::callbacks.sr_problem && !NativeSettingsUI::callbacks.sr_problem(device_data));
         DXRPasses::OnPresent(native_device, game_device_data.dxr_state);
         {
            const auto warmup_start = std::chrono::steady_clock::now();
            constexpr double kWarmupBudgetMs = 2.0;
            for (uint32_t i = 0; i < 4; i++)
            {
               uint32_t used = CharacterShading::WarmupPendingShaders(native_device, game_device_data.character_shading_state, 1);
               if (used == 0) used = DepthOfField::WarmupPendingShaders(native_device, game_device_data.depth_of_field_state, 1);
               if (used == 0) used = UnormRange::WarmupPendingShaders(native_device, game_device_data.unorm_range_state, 1);
               if (used == 0) used = VfxLights::WarmupPendingShaders(native_device, game_device_data.vfx_lights_state, 1);
               if (used == 0) break;
               const double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warmup_start).count();
               if (elapsed_ms >= kWarmupBudgetMs) break;
            }
         }

         auto& hc = FramePacing::GetHitchCounters();
         const DXR::HitchStats dxr_hs = DXRPasses::TakeHitchStats();
         hc.blas_built.fetch_add(dxr_hs.blas_built, std::memory_order_relaxed);
         hc.tex_built.fetch_add(dxr_hs.tex_built, std::memory_order_relaxed);
         hc.uv_built.fetch_add(dxr_hs.uv_built, std::memory_order_relaxed);
         hc.readback_kb.fetch_add(dxr_hs.readback_kb, std::memory_order_relaxed);
         hc.releases.fetch_add(dxr_hs.releases, std::memory_order_relaxed);
         hc.exec_wait_us.fetch_add(dxr_hs.exec_wait_us, std::memory_order_relaxed);
         hc.cap_wait_us.fetch_add(dxr_hs.cap_wait_us, std::memory_order_relaxed);
         hc.alloc_wait_us.fetch_add(dxr_hs.alloc_wait_us, std::memory_order_relaxed);
         hc.so_gs_created.fetch_add(DLAA::TakeCreatedCaptureShaders(), std::memory_order_relaxed);
         hc.shaders_created.fetch_add(
            CharacterShading::TakeFrameShadersCreated() + DepthOfField::TakeFrameShadersCreated() + UnormRange::TakeFrameShadersCreated(),
            std::memory_order_relaxed);
      }
      CullingFix::OnPresent(buffer_upgrades && DXRPasses::AnyEnabled() && game_device_data.dxr_state.dev.ready && game_device_data.dxr_state.pipelines_loaded, buffer_upgrades && Shadows::camera_fade_sphere);
#if DEVELOPMENT
      EventLauncher::OnPresent();
      DevIPC::OnPresent(native_device, device_data, game_device_data.dxr_state);
      FrameSnapshot::extra_writer = [&](const std::filesystem::path& folder) { DXRPasses::WriteSnapshotExtras(folder, game_device_data.dxr_state); };
      FrameSnapshot::OnPresent(native_device, cb_luma_global_settings.FrameIndex);
      FrameSnapshot::extra_writer = nullptr;
#endif
   }

   void OnDisplayComposed(ID3D11DeviceContext* native_device_context, DeviceData& device_data, const std::function<void(ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target)>& compose) override
   {
      FrameGeneration::OnDisplayComposed(native_device_context, compose);
   }

   void UpdateLumaInstanceDataCB(CB::LumaInstanceDataPadded& data, CommandListData& cmd_list_data, DeviceData& device_data) override
   {
      const auto& state = static_cast<GameDeviceDataBlueReflection*>(device_data.game)->dlaa_state;
      const bool active = DLAA::IsScheduled(device_data, state);
      data.GameData.DLAA = active ? 1.f : 0.f;
      data.GameData.JitterX = active && state.jitter ? state.jitter_x : 0.f;
      data.GameData.JitterY = active && state.jitter ? state.jitter_y : 0.f;
   }

   void LoadConfigs() override
   {
      reshade::api::effect_runtime* runtime = nullptr;
      reshade::get_config_value(runtime, NAME, "HDRHighlights", cb_luma_global_settings.GameSettings.HDRHighlights);
      reshade::get_config_value(runtime, NAME, "HDREffects", cb_luma_global_settings.GameSettings.HDREffects);
      for (const Switch& item : switches) reshade::get_config_value(runtime, NAME, item.key, *item.value);
      if (reshade::get_config_value(runtime, NAME, "UpscaleMode", RenderScale::chosen)) RenderScale::chosen = std::clamp<int>(RenderScale::chosen, RenderScale::Native, RenderScale::ModeCount - 1);
      reshade::get_config_value(runtime, NAME, "FrameGeneration", FrameGeneration::chosen);
      FrameGeneration::chosen = std::clamp(FrameGeneration::chosen, 0, int(FrameGeneration::UserBackend::Count) - 1);
      reshade::get_config_value(runtime, NAME, "DepthOfFieldSize", DepthOfField::size);
      reshade::get_config_value(runtime, NAME, "CutsceneDofStrength", CutsceneFocus::strength);
      reshade::get_config_value(runtime, NAME, "DepthOfFieldBokeh", DepthOfField::bokeh);
      reshade::get_config_value(runtime, NAME, "BloomSpread", Bloom::spread);
      reshade::get_config_value(runtime, NAME, "ShadowSoftness", Shadows::softness);
      reshade::get_config_value(runtime, NAME, "VolumetricFogShafts", VolumetricFog::shaft_strength);
      reshade::get_config_value(runtime, NAME, "VolumetricFogShadowContrast", VolumetricFog::shadow_contrast);
      reshade::get_config_value(runtime, NAME, "AmbientOcclusionStrength", AmbientOcclusion::strength);
      reshade::get_config_value(runtime, NAME, "BounceLight", AmbientOcclusion::bounce);
      reshade::get_config_value(runtime, NAME, "LightShaftContrast", LightShafts::contrast);
      reshade::get_config_value(runtime, NAME, "VideoHDR", VideoHDR::enabled);
      reshade::get_config_value(runtime, NAME, "VideoHDRStrength", VideoHDR::strength);
      reshade::get_config_value(runtime, NAME, "DXRReflections", DXRPasses::rt_reflections);
      reshade::get_config_value(runtime, NAME, "DXRGI", DXRPasses::rt_gi);
#if DEVELOPMENT
      reshade::get_config_value(runtime, NAME, "DXRShadows", DXRPasses::rt_shadows);
      reshade::get_config_value(runtime, NAME, "DXRSunSoftness", DXRPasses::sun_softness);
#endif
      reshade::get_config_value(runtime, NAME, "DXRGIStrength", DXRPasses::gi_strength);
      reshade::get_config_value(runtime, NAME, "DXRReflectionStrength", DXRPasses::refl_strength);
      reshade::get_config_value(runtime, NAME, "DXRCullKeepRadius", CullingFix::keep_radius_m);
      reshade::get_config_value(runtime, NAME, "FreeCamRestoreRailWalls", CullingFix::restore_rail_walls_in_freecam);
      reshade::get_config_value(runtime, NAME, "CameraUnlockLowAngles", CameraTools::unlock_low_angles);
      reshade::get_config_value(runtime, NAME, "CameraCutsceneWiggle", CameraTools::cutscene_wiggle);
      reshade::get_config_value(runtime, NAME, "CameraSmoothFollow", CameraTools::smooth_follow);
      reshade::get_config_value(runtime, NAME, "CameraSmoothFollowStrength", CameraTools::smooth_follow_strength);
      reshade::get_config_value(runtime, NAME, "CameraZoomScale", CameraTools::zoom_scale);
      reshade::get_config_value(runtime, NAME, "CameraEyeHeightOffset", CameraTools::eye_height_offset);
      reshade::get_config_value(runtime, NAME, "CameraTargetHeightOffset", CameraTools::target_height_offset);
      reshade::get_config_value(runtime, NAME, "CameraFovOffsetDeg", CameraTools::fov_offset_deg);
      reshade::get_config_value(runtime, NAME, "FreeCamSpeed", CameraTools::free_cam_speed);
      reshade::get_config_value(runtime, NAME, "FixSchoolMapHud", DebugTools::fix_school_map_hud);
      reshade::get_config_value(runtime, NAME, "QoLSprint", QoLTools::sprint_enabled);
      reshade::get_config_value(runtime, NAME, "QoLAlwaysSprint", QoLTools::always_sprint);
      reshade::get_config_value(runtime, NAME, "QoLSprintSpeed", QoLTools::sprint_multiplier);
      reshade::get_config_value(runtime, NAME, "QoL360Movement", QoLTools::smooth_360_movement);
      reshade::get_config_value(runtime, NAME, "QoLFootSlideFix", QoLTools::fix_foot_slide);
      reshade::get_config_value(runtime, NAME, "QoLCutsceneAutoplay", QoLTools::cutscene_autoplay);
      reshade::get_config_value(runtime, NAME, "QoLAutoplayDelay", QoLTools::autoplay_delay_sec);
      reshade::get_config_value(runtime, NAME, "QoLAutoplayIndicator", QoLTools::autoplay_indicator);
      reshade::get_config_value(runtime, NAME, "QoLSkipFMV", QoLTools::skip_fmv);
      reshade::get_config_value(runtime, NAME, "QoLBattleSpeed", QoLTools::battle_speed_enabled);
      reshade::get_config_value(runtime, NAME, "QoLBattleSpeedScale", QoLTools::battle_speed_scale);
      reshade::get_config_value(runtime, NAME, "QoLBattleSpeedIndicator", QoLTools::battle_speed_indicator);
      reshade::get_config_value(runtime, NAME, "QoLDrawDistance", QoLTools::extended_draw_distance);
      reshade::get_config_value(runtime, NAME, "QoLDrawDistanceScale", QoLTools::draw_distance_scale);
      reshade::get_config_value(runtime, NAME, "QoLSkipLogos", QoLTools::skip_startup_logos);
      reshade::get_config_value(runtime, NAME, "FastLoad", FastLoad::enabled);
      reshade::get_config_value(runtime, NAME, "QoLMuteInBackground", QoLTools::mute_in_background);
      VectorFonts::LoadConfigs(runtime);
      WindowFix::LoadConfigs(runtime);
      VfxLights::LoadConfigs(runtime);
      ControllerPrompts::LoadConfigs(runtime);
      FramePacing::LoadConfigs(runtime);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      reshade::api::effect_runtime* runtime = nullptr;
      const auto* gdd = static_cast<const GameDeviceDataBlueReflection*>(device_data.game);
      const bool dxr_ready = gdd && gdd->dxr_state.dev.ready && gdd->dxr_state.pipelines_loaded;
      const bool dxr_gi_on = buffer_upgrades && dxr_ready && DXRPasses::rt_gi;
      const bool dxr_sh_on = buffer_upgrades && dxr_ready && DXRPasses::rt_shadows;
      const bool dxr_refl_on = buffer_upgrades && dxr_ready && DXRPasses::rt_reflections;

      auto find_switch = [](bool* value) -> const Switch*
      {
         for (const Switch& item : switches)
            if (item.value == value) return &item;
         return nullptr;
      };
      auto draw_switch = [&](bool* value, bool available = true, const char* note = nullptr) -> bool
      {
         const Switch* const item = find_switch(value);
         if (!item) return false;
         if (!available) ImGui::BeginDisabled();
         const bool changed = ImGui::Checkbox(item->label, item->value);
         if (changed) reshade::set_config_value(runtime, NAME, item->key, *item->value);
         if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", item->tooltip);
         if (!available) ImGui::EndDisabled();
         if (note)
         {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", note);
         }
         return changed;
      };
      auto draw_checkbox = [&](const char* label, bool& value, const char* key, const char* tooltip) -> bool
      {
         const bool changed = ImGui::Checkbox(label, &value);
         if (changed && key) reshade::set_config_value(runtime, NAME, key, value);
         if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", tooltip);
         return changed;
      };
      auto draw_slider = [&](const char* label, float& value, float min_v, float max_v, float def_v, const char* key, const char* tooltip = nullptr, const char* fmt = "%.2f") -> bool
      {
         const bool changed = ImGui::SliderFloat(label, &value, min_v, max_v, fmt);
         if (changed && key) reshade::set_config_value(runtime, NAME, key, value);
         if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", tooltip);
         if (key) DrawResetButton(value, def_v, key, runtime);
         return changed;
      };

      // 1. Display, Frame Pacing & HDR
      if (ImGui::CollapsingHeader("Display, Frame Pacing & HDR", ImGuiTreeNodeFlags_DefaultOpen))
      {
         WindowFix::DrawImGuiSettings(runtime);
         FramePacing::DrawImGuiSettings(runtime);
         if (buffer_upgrades)
         {
            const bool upscale_disabled = device_data.sr_implementations_instances.empty()
               || device_data.sr_type == SR::Type::None
               || (gdd && gdd->dlaa_state.disabled_after_failures);
            if (upscale_disabled) ImGui::BeginDisabled();
            if (ImGui::Combo("Upscale Mode", &RenderScale::chosen, RenderScale::names, RenderScale::ModeCount)) reshade::set_config_value(runtime, NAME, "UpscaleMode", RenderScale::chosen);
            if (upscale_disabled) ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Native mode keeps the full resolution with native anti-aliasing. It replaces the game's FXAA.\nThe other modes draw the 3D scene smaller and upscale it to the output resolution. Faster, with a little less fine detail.\nThe width and height are divided by 1.5 (Quality), 1.7 (Balanced), 2 (Performance) or 3 (Ultra Performance).");
            const char* const sr_problem = RenderScale::failed && RenderScale::chosen != RenderScale::Native ? RenderScale::status
               : device_data.sr_implementations_instances.empty() ? "(no Super Resolution available)"
               : device_data.sr_type == SR::Type::None ? "(needs Super Resolution)"
               : gdd && gdd->dlaa_state.disabled_after_failures ? "(disabled after Super Resolution failures)"
               : RenderScale::chosen != RenderScale::active ? "(takes effect after restarting the game)"
               : nullptr;
            if (sr_problem)
            {
               ImGui::SameLine();
               ImGui::TextDisabled("%s", sr_problem);
            }
            const char* const frame_generation_problem = NativeSettingsUI::FrameGenerationProblem(device_data);
            if (frame_generation_problem) ImGui::BeginDisabled();
            const char* fg_preview = FrameGeneration::user_backend_names[std::clamp(FrameGeneration::chosen, 0, int(FrameGeneration::UserBackend::Count) - 1)];
            std::string fg_auto_label;
            if (FrameGeneration::chosen == int(FrameGeneration::UserBackend::Auto))
            {
               fg_auto_label = std::format("Auto ({})", FrameGeneration::IsGenerating() ? FrameGeneration::GetActiveProviderName() : FrameGeneration::GetBackendShortName(FrameGeneration::ResolveBackend(int(FrameGeneration::UserBackend::Auto))));
               fg_preview = fg_auto_label.c_str();
            }
            else if (FrameGeneration::IsGenerating())
            {
               fg_auto_label = std::format("{} ({})", fg_preview, FrameGeneration::GetActiveProviderName());
               fg_preview = fg_auto_label.c_str();
            }
            if (ImGui::BeginCombo("Frame Generation", fg_preview))
            {
               for (int i = 0; i < int(FrameGeneration::UserBackend::Count); i++)
               {
                  const auto ub = FrameGeneration::UserBackend(i);
                  const bool avail = FrameGeneration::IsBackendAvailable(ub);
                  if (!avail) ImGui::BeginDisabled();
                  const bool selected = FrameGeneration::chosen == i;
                  if (ImGui::Selectable(FrameGeneration::user_backend_names[i], selected) && avail)
                  {
                     FrameGeneration::chosen = i;
                     reshade::set_config_value(runtime, NAME, "FrameGeneration", FrameGeneration::chosen);
                  }
                  if (selected) ImGui::SetItemDefaultFocus();
                  if (!avail) ImGui::EndDisabled();
               }
               ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Shows a calculated picture between every two frames: 120 per second from a game at 60 fps. Motion gets smoother, and input reacts slightly later.\nSupports NVIDIA DLSS-G, AMD FidelityFX (FSR 4 / FSR 3.1), and Intel XeSS-FG.\nNeeds Super Resolution and a display with 100 Hz or more. While it is on, the Present Mode and the FPS limit are not used.");
            if (frame_generation_problem) ImGui::EndDisabled();
            if (const char* const note = frame_generation_problem ? frame_generation_problem : NativeSettingsUI::FrameGenerationNote(device_data))
            {
               ImGui::SameLine();
               ImGui::TextDisabled("(%s)", note);
            }

            if (cb_luma_global_settings.DisplayMode == DisplayModeType::HDR)
            {
               ImGui::Spacing();
               ImGui::Separator();
               ImGui::TextDisabled("HDR Tuning");
               auto& settings = cb_luma_global_settings.GameSettings;
               if (ImGui::SliderFloat("HDR Highlights", &settings.HDRHighlights, 0.f, 2.f))
               {
                  device_data.cb_luma_global_settings_dirty = true;
                  reshade::set_config_value(runtime, NAME, "HDRHighlights", settings.HDRHighlights);
               }
               if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("How bright everything gets that is cut off at white in SDR: sky, sunlit surfaces, light. 1 is the brightness the game calculates, 0 is the SDR image.");
               DrawResetButton(settings.HDRHighlights, default_luma_global_game_settings.HDRHighlights, "HDRHighlights", runtime);

               if (ImGui::SliderFloat("HDR Effects Glow", &settings.HDREffects, 0.f, 3.f))
               {
                  device_data.cb_luma_global_settings_dirty = true;
                  reshade::set_config_value(runtime, NAME, "HDREffects", settings.HDREffects);
               }
               if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("How much light sources glow: fragments, magic, sparks, and the crystals, flowers and signs of the Heartscape. They keep their colour, and hot cores are white.\n0 is no more light than other bright things get.");
               DrawResetButton(settings.HDREffects, default_luma_global_game_settings.HDREffects, "HDREffects", runtime);

               draw_checkbox("HDR Videos", VideoHDR::enabled, "VideoHDR", "The pre-rendered videos are SDR. This makes their lights and whites brighter. Everything else in them stays as it is.");
               if (VideoHDR::enabled)
               {
                  ImGui::Indent();
                  draw_slider("HDR Videos Strength", VideoHDR::strength, 0.f, 2.f, 1.f, "VideoHDRStrength", "How much brighter. 0 is the SDR video.");
                  ImGui::Unindent();
               }
            }
         }
         ImGui::Spacing();
      }

      if (buffer_upgrades)
      {
         // 2. Hardware Ray Tracing (DXR 1.1)
#if DEVELOPMENT
         const char* const dxr_header = "Hardware Ray Tracing (DXR 1.1)  [F8: Split-Screen A/B]###DXRSection";
#else
         const char* const dxr_header = "Hardware Ray Tracing (DXR 1.1)###DXRSection";
#endif
         if (ImGui::CollapsingHeader(dxr_header, ImGuiTreeNodeFlags_DefaultOpen))
         {
            if (gdd && !dxr_ready && DXRPasses::AnyEnabled())
            {
               const std::string status = gdd->dxr_state.dev.GetStatus();
               ImGui::TextDisabled(DXRPasses::init_failed ? "Unavailable, nothing below has an effect: %s" : "Starts with the next 3D scene (%s)", status.c_str());
            }
            draw_checkbox("Ray Traced Reflections (DXR)", DXRPasses::rt_reflections, "DXRReflections",
               "Replaces screen-space reflections with full 360-degree hardware ray traced reflections (static room + skinned characters). Eliminates SSR holes, border cutoffs, and silhouettes.");
            if (DXRPasses::rt_reflections)
            {
               ImGui::Indent();
               draw_slider("DXR Reflection Strength", DXRPasses::refl_strength, 0.25f, 2.f, 1.f, "DXRReflectionStrength");
               ImGui::Unindent();
            }
            draw_checkbox("Ray Traced GI & AO (DXR)", DXRPasses::rt_gi, "DXRGI",
               "Replaces screen-space AO with hardware ray traced global illumination & geometric RTAO (true 360-degree Kishida pastel color bounce, zero flat-surface halos).");
            if (DXRPasses::rt_gi)
            {
               ImGui::Indent();
               draw_slider("DXR GI Strength", DXRPasses::gi_strength, 0.f, 2.5f, 1.f, "DXRGIStrength");
               ImGui::Unindent();
            }
            if (DXRPasses::AnyEnabled())
            {
               draw_slider("DXR 360-Degree Keep Radius", CullingFix::keep_radius_m, 0.f, 35.f, 18.f, "DXRCullKeepRadius",
                  "Keeps walls, doors, trees, and NPCs within this radius behind/beside the camera un-culled so RT Reflections & RTGI see complete 360-degree geometry from frame 1 (0 = vanilla frustum culling).", "%.0f m");
            }
            ImGui::Spacing();
         }

         // 3. Shadows, Lighting & Atmosphere
         if (ImGui::CollapsingHeader("Shadows, Lighting & Atmosphere"))
         {
            ImGui::TextDisabled("Shadows");
            draw_switch(&Shadows::enabled);
            if (Shadows::enabled)
            {
               ImGui::Indent();
               draw_switch(&Shadows::distance_blur);
               if (Shadows::distance_blur)
               {
                  ImGui::Indent();
                  draw_slider("Shadow Softness", Shadows::softness, 0.5f, 3.f, 1.f, "ShadowSoftness",
                     "How wide the edges of shadows are. Below 1 the resolution of the shadow maps sets the limit in many places.");
                  ImGui::Unindent();
               }
               draw_switch(&Shadows::close_up);
               ImGui::Unindent();
            }

            ImGui::Spacing();
            ImGui::TextDisabled("Ambient Occlusion & Bounce");
            draw_switch(&AmbientOcclusion::enabled, !dxr_gi_on, dxr_gi_on ? "(replaced by DXR RTGI)" : nullptr);
            if (AmbientOcclusion::enabled || dxr_gi_on)
            {
               ImGui::Indent();
               draw_slider("Ambient Occlusion Strength", AmbientOcclusion::strength, 0.f, 2.f, 1.f, "AmbientOcclusionStrength",
                  "How dark corners and contacts get (applies to both screen-space AO and DXR RTAO).");
               draw_slider("Bounce Light", AmbientOcclusion::bounce, 0.f, 2.f, 1.f, "BounceLight",
                  "How much light and colour surfaces pass on to what is next to them (scales both screen-space bounce and DXR RTGI). 0 is none.");
               draw_switch(&AmbientOcclusion::contact_shadows, true, dxr_sh_on ? "(micro-contact AO active; sun CS replaced by RT Shadows)" : nullptr);
               ImGui::Unindent();
            }

            ImGui::Spacing();
            ImGui::TextDisabled("Dynamic World & Spell Lights");
            VfxLights::DrawImGuiSettings(runtime);

            ImGui::Spacing();
            ImGui::TextDisabled("Fog, Sunbeams & Sky");
            draw_switch(&VolumetricFog::enabled);
            if (VolumetricFog::enabled)
            {
               ImGui::Indent();
               draw_slider("Volumetric Sunbeams", VolumetricFog::shaft_strength, 0.f, 2.5f, 1.f, "VolumetricFogShafts",
                  "Intensity of 3D shadow-marched volumetric sunbeams streaming through windows, pillars, and trees.");
               draw_slider("Fog Shadow Contrast", VolumetricFog::shadow_contrast, 0.f, 1.5f, 1.f, "VolumetricFogShadowContrast",
                  "How strongly atmospheric fog dims in shadowed areas relative to sunlit volumes.");
               ImGui::Unindent();
            }
            draw_switch(&LightShafts::enabled);
            if (LightShafts::enabled)
            {
               ImGui::Indent();
               draw_slider("Light Shaft Contrast", LightShafts::contrast, 1.f, 2.5f, 1.5f, "LightShaftContrast",
                  "How clearly the rays stand out from the gaps between them. 1 is the original's contrast. The light as a whole stays the same.");
               ImGui::Unindent();
            }
            draw_switch(&Clouds::enabled);
            ImGui::Spacing();
         }

         // 4. Reflections, Water & Post-Processing
         if (ImGui::CollapsingHeader("Reflections, Water & Post-Processing"))
         {
            draw_switch(&PostUpgrades::upgrade_reflections, true, dxr_refl_on ? "(DXR active; SSR mip upgrade on)" : nullptr);
            draw_switch(&PostUpgrades::upgrade_water);
            draw_switch(&PostUpgrades::always_animate_water);
            ImGui::Spacing();
            draw_switch(&Bloom::enabled);
            if (Bloom::enabled)
            {
               ImGui::Indent();
               draw_slider("Bloom Spread", Bloom::spread, 0.f, 1.f, 0.5f, "BloomSpread",
                  "How much of the glow leaves the narrow halo of the original. 0 is the original.");
               ImGui::Unindent();
            }
            draw_switch(&DepthOfField::enabled);
            if (DepthOfField::enabled)
            {
               ImGui::Indent();
               draw_switch(&DepthOfField::adaptive);
               draw_slider("Depth of Field Size", DepthOfField::size, 0.25f, 1.5f, 1.f, "DepthOfFieldSize",
                  "How large the blur is. 1 looks like the game at 1080p. The game itself blurs half as much at 4K, which is 0.5 here.");
               draw_slider("Depth of Field Bokeh", DepthOfField::bokeh, 0.f, 1.f, 0.85f, "DepthOfFieldBokeh",
                  "Optical lens bokeh strength. Uses smooth circular lens blur in the real world and crisp rounded hexagonal bokeh in the Common.\n0 is a pure smooth blur everywhere.");
               ImGui::Unindent();
            }
            draw_switch(&CutsceneFocus::enabled);
            if (CutsceneFocus::enabled)
            {
               ImGui::Indent();
               draw_slider("Cutscene Depth of Field Strength", CutsceneFocus::strength, 0.f, 2.f, 1.f, "CutsceneDofStrength",
                  "How much is blurred in the shots that the game leaves without depth of field. Shots that have one keep the original's.");
               if (ImGui::Button("Reload Cutscene Depth of Field File")) CutsceneFocus::reload_overrides = true;
               ImGui::Unindent();
            }
            draw_switch(&FreezeFrame::enabled);
            ImGui::Spacing();
            draw_switch(&CameraTools::extended_far_clip);
            draw_switch(&DepthPrecision::enabled);
            ImGui::Spacing();
         }

         // 5. Characters & Outlines
         if (ImGui::CollapsingHeader("Characters & Outlines"))
         {
            draw_switch(&PostUpgrades::smooth_skin_sss);
            draw_switch(&CharacterShading::soft_skin_edges);
            draw_switch(&CharacterShading::smooth_toon_edges);
            draw_switch(&CharacterShading::limit_hair_glints);
            ImGui::Spacing();
            draw_switch(&CharacterShading::continuous_outlines);
            draw_switch(&CharacterShading::steady_outlines);
            draw_switch(&CharacterShading::outline_fog_blend_enabled);
            ImGui::Spacing();
         }
      }

      // 6. UI, Text & Controller
      if (ImGui::CollapsingHeader("UI, Text & Controller"))
      {
         ControllerPrompts::DrawImGuiSettings(runtime);
         ImGui::Spacing();
         VectorFonts::DrawImGuiSettings(runtime);
         ImGui::Spacing();
         draw_checkbox("Fix School Map HUD Overlap", DebugTools::fix_school_map_hud, "FixSchoolMapHud",
            "Suppresses the overlapping field exploration control prompt in the bottom-right corner while the School Map overlay is open.");
         draw_checkbox("Hide HUD (F10)", DebugTools::hide_hud, nullptr,
            "Hides the game's HUD & overlays for clean screenshots and inspection (toggle anytime with F10). Not saved across restarts.");
         ImGui::Spacing();
      }

      // 7. Quality of Life
      if (ImGui::CollapsingHeader("Quality of Life"))
      {
         ImGui::TextDisabled("Movement");
         draw_checkbox("Sprint (Hold Shift / RT, or Tap L3)", QoLTools::sprint_enabled, "QoLSprint",
            "Lets Hinako sprint across both School and The Common by holding Shift or Right Trigger, or tapping L3 to toggle. Run animation speed scales naturally.");
         if (QoLTools::sprint_enabled)
         {
            ImGui::Indent();
            draw_slider("Sprint Speed", QoLTools::sprint_multiplier, 1.00f, 4.00f, 1.45f, "QoLSprintSpeed", nullptr, "%.2fx");
            draw_checkbox("Always Sprint", QoLTools::always_sprint, "QoLAlwaysSprint", "Automatically sprints whenever moving at full tilt.");
            ImGui::Unindent();
         }
         draw_checkbox("True 360-Degree Movement & Camera Deadzone Fix", QoLTools::smooth_360_movement, "QoL360Movement",
            "Replaces the game's sticky axial cross-deadzone on BOTH left stick (Hinako 360-degree movement) and right stick (Common camera rotation) with a smooth circular radial deadzone.");
         draw_checkbox("Sync Walk & Run Cycles (Fix Foot Sliding)", QoLTools::fix_foot_slide, "QoLFootSlideFix",
            "Matches Hinako's walk and run animation playback speeds to her true ground velocity in both School and The Common, removing vanilla's 1.0x floor and Common ice-skating.");

         ImGui::Spacing();
         ImGui::TextDisabled("Cutscenes & Battles");
         draw_checkbox("Cutscene Autoplay (RB in Cutscenes / F7)", QoLTools::cutscene_autoplay, "QoLCutsceneAutoplay",
            "Automatically advances cutscene dialogue after text and voice finish (toggle with RB during cutscenes/dialogue, or F7 anytime). Non-voiced lines wait proportionally to text length; always pauses on choices.");
         if (QoLTools::cutscene_autoplay)
         {
            ImGui::Indent();
            draw_slider("Autoplay Pauses", QoLTools::autoplay_delay_sec, 0.2f, 4.0f, 1.0f, "QoLAutoplayDelay", nullptr, "%.2fx");
            draw_checkbox("Autoplay On-Screen Indicator", QoLTools::autoplay_indicator, "QoLAutoplayIndicator",
               "Shows an AUTO badge in the top right corner during dialogue. Its diamond fills up until the next line, and pulses while a voice is speaking.");
            ImGui::Unindent();
         }
         draw_checkbox("Faster Battles (F6 / RB in Battle, Hold RT)", QoLTools::battle_speed_enabled, "QoLBattleSpeed",
            "Speeds up combat only (toggle with RB in battle or F6, or hold RT during battle to temporarily fast-forward). Exploration, cutscenes, victory animation, and results stay at normal speed.");
         ImGui::Indent();
         draw_slider("Battle Speed", QoLTools::battle_speed_scale, 1.0f, 2.5f, 1.5f, "QoLBattleSpeedScale", nullptr, "%.2fx");
         draw_checkbox("Battle Speed Timeline Indicator", QoLTools::battle_speed_indicator, "QoLBattleSpeedIndicator",
            "Shows a compact speed badge to the right of the battle timeline whenever battle fast-forward is active.");
         ImGui::Unindent();
         draw_checkbox("Skip Any FMV (Esc / Space / Start / B)", QoLTools::skip_fmv, "QoLSkipFMV",
            "Allows cleanly skipping all pre-rendered FMVs including unskippable intro/story movies.");

         ImGui::Spacing();
         ImGui::TextDisabled("Loading, Draw Distance & Audio");
         draw_checkbox("Faster Loading", FastLoad::enabled, "FastLoad",
            "Unpacks rooms with up to 8 threads instead of one. The game's own code does the work, and the data is the same.");
         draw_checkbox("Skip Startup Logos", QoLTools::skip_startup_logos, "QoLSkipLogos",
            "Goes straight to the title once loading has finished (about 6 seconds faster). Applies from the next launch.");
         draw_checkbox("Extended NPC & Effect Draw Distance", QoLTools::extended_draw_distance, "QoLDrawDistance",
            "Characters, objects and effects appear farther away than the game's own limit (usually 100 m).");
         if (QoLTools::extended_draw_distance)
         {
            ImGui::Indent();
            draw_slider("Draw Distance", QoLTools::draw_distance_scale, 1.0f, 3.0f, 2.f, "QoLDrawDistanceScale", nullptr, "%.1fx");
            ImGui::Unindent();
         }
         draw_checkbox("Mute in Background", QoLTools::mute_in_background, "QoLMuteInBackground",
            "Mutes the game while another application has focus.");
         ImGui::Spacing();
      }

      // 8. Camera & Photo Mode
      if (ImGui::CollapsingHeader("Camera & Photo Mode"))
      {
         const bool cam_hook_ok = CameraTools::cam_hook_ok.load(std::memory_order_relaxed);
         if (!cam_hook_ok) ImGui::BeginDisabled();
         if (ImGui::Checkbox("Free Cam (F9 / L3+R3)", &CameraTools::free_cam))
         {
            if (CameraTools::free_cam) CameraTools::ResetFreeCam();
         }
         if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Full 6-DOF Free Camera (toggle anytime with F9 or clicking L3+R3 together; mutes game controller & keyboard input while active).\nKeyboard: I/K/J/L or Numpad 8/5/4/6 = move, U/O or Numpad 7/9 = down/up, Arrow Keys = look, Shift = fast, Ctrl = slow.\nGamepad: Left Stick = move, Right Stick = look, RT/LT = up/down, RB/LB = zoom in/out, D-Pad Left/Right = tilt, D-Pad Up/Down = FOV, R3 = reset zoom/FOV/tilt.");
         if (!cam_hook_ok)
         {
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextDisabled("(camera hook inactive)");
         }
         if (cam_hook_ok && CameraTools::free_cam)
         {
            ImGui::Indent();
            draw_slider("Free Cam Speed", CameraTools::free_cam_speed, 40.f, 1000.f, 260.f, "FreeCamSpeed", nullptr, "%.0f");
            draw_checkbox("Restore Hidden Scenery in Free Cam", CullingFix::restore_rail_walls_in_freecam, "FreeCamRestoreRailWalls",
               "Shows walls and scenery that the game hides for its own fixed camera while Free Cam is active.");
            if (ImGui::Button("Snap Free Cam to Game Camera")) CameraTools::ResetFreeCam();
            ImGui::Unindent();
         }

         draw_checkbox("Smoother Camera", CameraTools::smooth_follow, "CameraSmoothFollow",
            "Critically-damped camera follow smoothing with soft ease-in/ease-out.");
         if (CameraTools::smooth_follow)
         {
            ImGui::Indent();
            draw_slider("Follow Smoothness", CameraTools::smooth_follow_strength, 0.f, 1.f, 0.65f, "CameraSmoothFollowStrength");
            ImGui::Unindent();
         }
         draw_checkbox("Unlock Low-Angle Camera (Gamepad)", CameraTools::unlock_low_angles, "CameraUnlockLowAngles",
            "Smoothly lets the controller right stick tilt past the game's low-angle clamp and wiggle fixed-camera rooms while always pivoting around Hinako (click R3 to reset).");
         draw_checkbox("Cutscene Look-Around (Right Stick)", CameraTools::cutscene_wiggle, "CameraCutsceneWiggle",
            "Lets the controller right stick gently look around in cutscenes. The camera glides back to the original shot when you let go (click R3 to return at once).");
         if (buffer_upgrades) draw_switch(&Shadows::camera_fade_sphere);

         ImGui::Spacing();
         draw_slider("Camera Zoom Distance", CameraTools::zoom_scale, 0.05f, 2.0f, 1.f, "CameraZoomScale",
            "Scales gameplay camera distance (pull down to 0.05x for close-up / first-person view).", "%.2fx");
         draw_slider("Camera Low-Angle Offset", CameraTools::eye_height_offset, -120.f, 120.f, 0.f, "CameraEyeHeightOffset",
            "Lowers or raises the gameplay camera past the game's built-in low-angle restriction.", "%.0f cm");
         draw_slider("Camera Target Height", CameraTools::target_height_offset, -80.f, 80.f, 0.f, "CameraTargetHeightOffset", nullptr, "%.0f cm");
         draw_slider("Camera FOV Offset", CameraTools::fov_offset_deg, -30.f, 45.f, 0.f, "CameraFovOffsetDeg", nullptr, "%+.1f deg");
         ImGui::Spacing();
      }
   }

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override
   {
      ImGui::Checkbox("Smooth Shading Ramps", &ramp_upgrades);
      ImGui::Checkbox("Log Buffer Report (slow)", &BufferReport::enabled);
      ImGui::Checkbox("DXR Split-Screen A/B (F8: Left=Vanilla, Right=DXR)", &DXRPasses::split_screen_ab);
      if (ImGui::Checkbox("Experimental: Hybrid RT Shadows (DXR)", &DXRPasses::rt_shadows))
         reshade::set_config_value(nullptr, NAME, "DXRShadows", DXRPasses::rt_shadows);
      if (DXRPasses::rt_shadows)
      {
         ImGui::Indent();
         if (ImGui::SliderFloat("DXR Sun Softness", &DXRPasses::sun_softness, 0.25f, 3.f, "%.2f"))
            reshade::set_config_value(nullptr, NAME, "DXRSunSoftness", DXRPasses::sun_softness);
         ImGui::Unindent();
      }
      ImGui::Text("Shading ramps upgraded: %u (pending: %u)", RampUpgrade::upgraded_count.load(), RampUpgrade::pending_count.load());
      ImGui::Text("Reflection shaders patched: %u", SaturateOutput::patched_count.load());
      ImGui::Text("Interface shaders limited: %u, draws clipped: %u", UnormRange::limited_shaders.load(), UnormRange::clipped_draws.load());
      ImGui::Text("HDR: %u composites, %u interface draws, %u effects propagated, %u copies to the screen", HDROutput::composites.load(), HDROutput::covers.load(), HDROutput::propagations.load(), HDROutput::copies.load());
      ImGui::Text("Glowing surfaces: %u captured, %u with fog, %u drawn", Emission::captures.load(), Emission::fogs.load(), Emission::resolves.load());
      const auto* gdd = static_cast<const GameDeviceDataBlueReflection*>(device_data.game);
      ImGui::Text("Light shafts: %u draws, depth of field: %u (sheer splits: %u, adaptive: %u, common bokeh: %.0f%%)", LightShafts::draws.load(), DepthOfField::draws.load(), DepthOfField::translucent_splits.load(), DepthOfField::adaptive_draws.load(), gdd ? gdd->depth_of_field_state.common_blend * 100.f : 0.f);
      ImGui::Text("Shadows: %u casters moved, %u masks drawn, %u kept, %u forward draws (%u patched, %u fade-sphere)", Shadows::caster_draws.load(), Shadows::masks.load(), Shadows::kept_masks.load(), Shadows::forward_draws.load(), Shadows::forward_patched.load(), Shadows::fade_sphere_patched.load());
      ImGui::Text("Shadow maps read: %u steady, %u loose, %u of the game, %u close up", Shadows::sharp_maps.load(), Shadows::loose_maps.load(), Shadows::game_maps.load(), Shadows::near_maps.load());
      ImGui::Text("Post upgrades: %u SSS, %u SSR, %u water (%u unfrozen) | FreezeFrames: %u cap / %u hi-res", PostUpgrades::sss_draws.load(), PostUpgrades::ssr_draws.load(), PostUpgrades::water_draws.load(), PostUpgrades::water_unfrozen_draws.load(), FreezeFrame::captures.load(), FreezeFrame::substitutions.load());
      ImGui::Text("Cutscene focus: %s", CutsceneFocus::GetStatus().c_str());
      ImGui::Text("QoLTools: %s | move hits: %u | sprint: %.2fx | autoplay: %u | fmv skips: %u", QoLTools::Get().status.c_str(), QoLTools::move_hits.load(), QoLTools::live_sprint_scale.load(), QoLTools::autoplay_advances.load(), QoLTools::fmv_skips.load());
      ImGui::Text("Ambient occlusion: %u draws, %u times without the lighting", AmbientOcclusion::draws.load(), AmbientOcclusion::missed.load());
      ImGui::Text("Character shaders: %u patched, %u failed. Draws: %u light, %u hair (%u split), %u outlines (%u GS)", CharacterShading::patched_shaders.load(), CharacterShading::failed_shaders.load(), CharacterShading::light_draws.load(), CharacterShading::hair_draws.load(), CharacterShading::hair_splits.load(), CharacterShading::outline_draws.load(), CharacterShading::outline_gs_draws.load());
      VectorFonts::DrawImGuiStatus();
      ImGui::Text("UIPolish: G1T hooks %u/4 (%u overrides) | .kscl mips %u built (%u draws) | tilted AA %u draws",
         UIPolish::hooks_installed.load(), UIPolish::logical_dim_overrides.load(),
         UIPolish::built_mipchains.load(), UIPolish::mip_draws.load(), UIPolish::tilted_aa_draws.load());
      ImGui::Text("HDR videos: %u draws, %u players open", VideoHDR::draws.load(), VideoHDR::players.load());
      ImGui::Text("DLAA: %u frames, %u new starts, %u dropped, %u repaired%s. Last frame: %u jittered, %u captured (%u verts), %u moving", DLAA::frames.load(), DLAA::resets.load(), DLAA::dropped_jobs.load(), DLAA::repaired_buffers.load(), (gdd && gdd->dlaa_state.disabled_after_failures) ? " [DISABLED after failures]" : "", DLAA::jittered_draws.load(), DLAA::captured_draws.load(), DLAA::captured_vertices.load(), DLAA::moving_draws.load());
      if (gdd)
      {
         const auto& sc = DXRPasses::GlobalScene();
         const std::string dxr_status = gdd->dxr_state.dev.GetStatus();
         ImGui::Text("DXR 1.1: %s | BLAS: %u (miss %u), TLAS: %u, skin: %u, hair: %u (ovf %u), runs: %u pre / %u refl", dxr_status.c_str(), sc.stat_static_blas.load(), sc.stat_missing_blas.load(), sc.stat_tlas_instances.load(), sc.stat_skin_verts.load(), sc.stat_hair_verts.load(), gdd->dxr_state.stat_so_overflows.load(), gdd->dxr_state.stat_prelight_runs.load(), gdd->dxr_state.stat_refl_runs.load());
         ImGui::Text("DXR buffers: %u captured, %u empty-at-init, %u gpu-readback | valid: sh=%d gi=%d refl=%d", sc.stat_captured_buffers.load(), sc.stat_empty_buffers.load(), sc.stat_gpu_readbacks.load(), int(gdd->dxr_state.valid_shadows.load()), int(gdd->dxr_state.valid_gi.load()), int(gdd->dxr_state.valid_refl.load()));
      }
      {
         auto& cs = CameraTools::Get();
         const std::lock_guard lock(cs.mutex);
         ImGui::Text("CameraTools: %s (hits: %u)", cs.status.c_str(), CameraTools::cam_hits.load());
      }
      ImGui::Text("CullingFix: %s | kept/frame: %u (r=%.0fm) | rail restores: %u",
         CullingFix::Get().status.c_str(), CullingFix::stat_kept_last_frame.load(), CullingFix::keep_radius_m, CullingFix::stat_rail_restores.load());
      ImGui::Text("Battle depth: %s | %s, near %.0f cm, far %.0f m, closest %.0f cm | raises %u, drops %u, cuts %u",
         DepthPrecision::Get().status.c_str(), DepthPrecision::InBattle() ? "battle" : "idle",
         DepthPrecision::stat_near.load(), DepthPrecision::stat_far.load() / 100.f, DepthPrecision::stat_nearest.load(),
         DepthPrecision::stat_raises.load(), DepthPrecision::stat_drops.load(), DepthPrecision::stat_cuts.load());
      ImGui::Checkbox("Log Archive Loading Times", &FastLoad::log_archives);
      ImGui::Text("FastLoad: %s | %u archives, %u parallel, %.0f MB, %u zero keys skipped | last %.0f ms, slowest %.0f ms",
         FastLoad::Get().status.c_str(), FastLoad::archives_total.load(), FastLoad::archives_parallel.load(),
         FastLoad::archive_bytes.load() / 1e6, FastLoad::xor_skips.load(), FastLoad::last_ms.load(), FastLoad::slowest_ms.load());
      ImGui::Text("Buffer upgrades: %s", buffer_upgrades ? "on" : "off");
      ImGui::Separator();
      ImGui::TextUnformatted("Track C Engine Optimizations & HUD Fixes");
      ImGui::Checkbox("Skip Dead Native HBAO Passes (5/frame)", &AmbientOcclusion::skip_dead_hbao);
      ImGui::Checkbox("Skip Dead Native Star/DoF Passes (21/frame)", &DepthOfField::skip_dead_post);
      ImGui::Checkbox("Skip Dead Cloud Height Pass (1/frame)", &Clouds::skip_dead_height);
      ImGui::Checkbox("Selective 16x AF + Full Mips (SamplerUpgrades)", &SamplerUpgrades::enabled);
      ImGui::Text("Skipped dead passes: %u HBAO, %u star/flare, %u DoF, %u cloudheight",
         AmbientOcclusion::skipped_hbao_passes.load(), DepthOfField::skipped_star_passes.load(),
         DepthOfField::skipped_dof_passes.load(), Clouds::skipped_height_passes.load());
      ImGui::Text("Sampler upgrades: %u binds across %u draws | School Map HUD skips: %u",
         SamplerUpgrades::upgraded_binds.load(), SamplerUpgrades::upgraded_draws.load(), DebugTools::skipped_overlap_hud_draws.load());
      FramePacing::DrawImGuiDevTelemetry();
      GpuProfiler::DrawImGuiDevPanel();
   }
#endif

   void PrintImGuiAbout() override
   {
      ImGui::TextUnformatted("Luma for \"Blue Reflection\"");
      ImGui::NewLine();
      ImGui::TextWrapped("HDR output, higher precision, DLAA, cleaner shadows, light and post processing, optional hardware ray tracing, and camera, controller and quality of life options.");
      ImGui::TextWrapped("Built with the Luma Framework and ReShade.");
      ImGui::TextWrapped("Uses NVIDIA DLSS / DLSS Frame Generation (NVIDIA RTX) by NVIDIA Corporation, AMD FidelityFX Super Resolution / Frame Generation by Advanced Micro Devices, Inc., and Intel XeSS / XeSS Frame Generation by Intel Corporation. None of these companies made or endorse this mod. Their terms are in the \"Licenses\" folder of the download.");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      uint32_t mod_version = 1;
      Globals::SetGlobals(PROJECT_NAME, "Blue Reflection Luma mod", "", mod_version);
      HookMemory::Reserve();
      force_borderless = true;
      force_ignore_dpi = true;

      std::error_code error;
#if DEVELOPMENT
      buffer_upgrades = ramp_upgrades = std::filesystem::exists(System::GetModulePath(hModule).parent_path() / "luma-upgrades.on", error);
#else
      buffer_upgrades = ramp_upgrades = !std::filesystem::exists(System::GetModulePath(hModule).parent_path() / "luma-upgrades.off", error);
#endif

      shader_hashes_final_composite.pixel_shaders.emplace(Shader::Hash_StrToNum("72486A64"));

      if (buffer_upgrades)
      {
         swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
         swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
         OpaqueAlpha::enabled = true;
         UnormRange::enabled = true;
         HDROutput::enabled = true;
         texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;

         // Everything after the tone curve: upgraded by pass, so only the buffers that hold the finished image change.
         // They keep the original's 0-1 range (see "KIDSEncode()" in the shaders), with 16 bits of precision instead of 8.
         for (const uint32_t hash : {
                 0x72486A64u, // Final composite + tonemap
                 0x5548DA00u, // SBG composite + tonemap
                 0xE4FBA656u, // SBG FXAA
                 0x87D8D283u, // FXAA
                 0x7894FC68u, // Gamma
              })
         {
            auto_texture_format_upgrade_shader_hashes[hash] = { { 0 }, {} };
         }
         // Copies of the finished image follow
         enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectDependencies;

         // Scene color, bloom, DoF and the other linear HDR buffers, if the game used the low precision float format for them (6 bits per channel).
         // Do NOT add the 8 and 16 bit UNORM formats here: the GBuffer is made of them, and it packs integers (material and gloss ids in the top byte of 16 bit UNORM),
         // that don't survive a 16 bit float.
         texture_upgrade_formats = {
            reshade::api::format::r11g11b10_float,
         };
         texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::All;
      }
      else
      {
         swapchain_format_upgrade_type = TextureFormatUpgradesType::None;
         swapchain_upgrade_type = SwapchainUpgradeType::None;
         texture_format_upgrades_type = TextureFormatUpgradesType::None;
         // Otherwise Luma would still apply its SDR gamma handling on top of the original image
         force_disable_display_composition = true;
      }
      enable_samplers_upgrade = buffer_upgrades; // 16x anisotropic filtering where the game has 4x: the textures of scenery and characters. Nothing else, so colour ramps, shadow maps and effects are read as before

      default_luma_global_game_settings.HDRHighlights = 1.f;
      default_luma_global_game_settings.HDREffects = 1.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
      dlss_render_preset = 11u; // Preset K (Transformer v2): 3.2x faster & -63W vs M at native 4K DLAA with equal clarity; avoids DLSS 310.9.16 Default(0) picking heavy 4.6ms model

#if DEVELOPMENT
      RegisterShaderNames();
      FrameSnapshot::Init(System::GetModulePath(hModule).parent_path());
#endif
      DXRPasses::InitShaderDir(System::GetModulePath(hModule).parent_path());
      ControllerPrompts::Init(System::GetModulePath(hModule).parent_path());
      FramePacing::OnProcessAttach();

      game = new BlueReflection();
   }

   if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      reshade::unregister_overlay("OSD", OnAutoplayHudOverlay);
      UIPolish::UnregisterEvents();
      ControllerPrompts::UnregisterEvents();
      reshade::unregister_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchainEvent);
      reshade::unregister_event<reshade::addon_event::set_fullscreen_state>(OnSetFullscreenStateEvent);
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegionEvent);
      reshade::unregister_event<reshade::addon_event::map_texture_region>(OnMapTextureRegionEvent);
      reshade::unregister_event<reshade::addon_event::update_texture_region>(OnUpdateTextureRegionEvent);
      reshade::unregister_event<reshade::addon_event::update_texture_region_command>(OnUpdateTextureRegionCommandEvent);
      const bool process_terminating = (lpReserved != nullptr);
      NativeSettingsUI::Shutdown(process_terminating);
#if DEVELOPMENT
      EventLauncher::Shutdown(process_terminating);
#endif
      QoLTools::Shutdown(process_terminating);
      FastLoad::Shutdown(process_terminating);
      VectorFonts::Shutdown(process_terminating);
      UIPolish::Shutdown(process_terminating);
      WindowFix::OnProcessDetach(process_terminating);
      CutsceneFocus::Shutdown(process_terminating);
      CameraTools::Shutdown(process_terminating);
      DepthPrecision::Shutdown(process_terminating);
      CullingFix::Shutdown(process_terminating);
      RenderScale::Shutdown(process_terminating);
      FramePacing::OnProcessDetach(lpReserved != nullptr);
      if (!lpReserved)
      {
         FrameGeneration::Release();
         FreezeFrame::OnDestroyDevice(nullptr);
         DebugTools::OnDestroyDevice(nullptr);
         NativeSettingsUI::OnDestroyDevice(nullptr);
         ControllerPrompts::OnDestroyDevice(nullptr);
#if DEVELOPMENT
         DrawProfiler::Shutdown();
#endif
         GpuProfiler::Shutdown();
      }
   }
   if (ul_reason_for_call == DLL_PROCESS_DETACH && OpaqueAlpha::enabled)
   {
      reshade::unregister_event<reshade::addon_event::execute_secondary_command_list>(OnExecuteSecondaryCommandListEvent);
      reshade::unregister_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindTargetsEvent);
      reshade::unregister_event<reshade::addon_event::clear_depth_stencil_view>(OnClearDepthEvent);
      DXRPasses::UnregisterEvents();
      OpaqueAlpha::UnregisterEvents();
      VideoHDR::UnregisterEvents();
      ConstantWatch::UnregisterEvents();
   }

   const BOOL loaded = CoreMain(hModule, ul_reason_for_call, lpReserved);

   if (ul_reason_for_call == DLL_PROCESS_ATTACH && loaded)
   {
      NativeSettingsUI::callbacks = MakeNativeSettingsCallbacks();
      reshade::register_overlay("OSD", OnAutoplayHudOverlay);
      ControllerPrompts::RegisterEvents();
      UIPolish::RegisterEvents();
      reshade::register_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchainEvent);
      reshade::register_event<reshade::addon_event::set_fullscreen_state>(OnSetFullscreenStateEvent);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegionEvent);
      reshade::register_event<reshade::addon_event::map_texture_region>(OnMapTextureRegionEvent);
      reshade::register_event<reshade::addon_event::update_texture_region>(OnUpdateTextureRegionEvent);
      reshade::register_event<reshade::addon_event::update_texture_region_command>(OnUpdateTextureRegionCommandEvent);
   }
   if (ul_reason_for_call == DLL_PROCESS_ATTACH && loaded && OpaqueAlpha::enabled)
   {
      OpaqueAlpha::RegisterEvents();
      VideoHDR::RegisterEvents();
      ConstantWatch::RegisterEvents();
      DXRPasses::RegisterEvents();
      reshade::register_event<reshade::addon_event::execute_secondary_command_list>(OnExecuteSecondaryCommandListEvent);
      reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindTargetsEvent);
      reshade::register_event<reshade::addon_event::clear_depth_stencil_view>(OnClearDepthEvent);
   }

   return loaded;
}
