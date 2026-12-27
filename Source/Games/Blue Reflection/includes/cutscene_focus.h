#pragma once

#ifndef BR_CUTSCENE_FOCUS_TEST // The offline checks bring their own
#include <safetyhook.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// Depth of field of cutscenes. The game blurs with a table of 512 steps (amount of blur by depth), which it makes from a focus distance, an aperture and the field of view:
//    amount in pixels = |1 - focus / distance| * aperture * height / (2 * focus * tan(fov / 2))
// We only change the numbers that go into it, so every blur (near and far) is the game's own:
//  1. The height is always 1080. The game takes that of the output, so at 4K everything got twice the blur, and what is in focus shrank to half the depth.
//  2. 57 events set an aperture somewhere ("graded"). They keep focus and aperture of every shot, also those that are flat on purpose.
//  3. The other events have none at all. Their shots get one: focus on who speaks, or else on whom the camera looks at, with the aperture that the artists use for that lens.
//  4. Single shots can be changed with "Luma-BlueReflection-CutsceneDoF.txt", see "ParseOverrides()".
// Hooks (all verified by their bytes, installed after SteamStub unpacked the code, only in BLUE_REFLECTION.exe). Addresses are relative to the exe:
//  - 0xCEAB4F, in ktgl::CPostEffectFunctorDOFMergeForKids (0xCEA9A0): the numbers are on the stack, and the table isn't made yet
//  - 0x5A01C0, Event::Exec(command): sequence (0x77000001) and aperture (0x750000A0) of the script
//  - 0x86FBC0, CameraCFieldMap::Command(command): camera shots (0x74100014) don't go through Event::Exec
//  - 0x311930, B3Balloon::Update: the line of dialogue, and who says it
//  - 0xB3320, S_CAMERA::SetPose: once per frame on the thread of the game, after the event moved everybody. "CameraTools" has a hook further down in it (0xB338E)
namespace CutsceneFocus
{
   inline bool enabled = true;
   inline bool fix_4k_dof_scale = true;
   inline float strength = 1.f; // Of the aperture in shots that have none ("CutsceneDofStrength", 0 to 2)
   inline std::atomic<uint32_t> draws = 0; // Tables that we changed the focus of

   // From DevIPC, for the frames as long as they are set. Negative: off
   inline std::atomic<float> live_focus_cm = -1.f;
   inline std::atomic<float> live_aperture = -1.f;

   inline std::atomic<bool> installed = false;
   inline std::atomic<bool> lut_hook_ok = false;
   inline std::atomic<bool> event_hook_ok = false;   // Event::Exec, SetPose and the getters
   inline std::atomic<bool> shot_hook_ok = false;
   inline std::atomic<bool> balloon_hook_ok = false;
   inline std::atomic<bool> event_active = false;
   inline std::atomic<bool> free_cam_active = false; // Its look-at point is made up
   inline std::atomic<bool> reload_overrides = false;
   inline std::atomic<uint32_t> active_calls = 0;
   inline std::atomic<uint32_t> cut_count = 0;
   inline std::atomic<bool> want_gpu_focus = false;  // The game knows of nobody in this shot
   inline std::atomic<float> gpu_focus_cm = 0.f;     // 0: none
   inline std::atomic<uint32_t> gpu_focus_cut = 0;   // "cut_count" when it was measured
   inline std::atomic<uint32_t> gpu_dispatches = 0, gpu_reads = 0;
   inline std::atomic<float> near_cm = 0.f, far_cm = 0.f;
   inline std::atomic<float> near_blur_ndc_z = 0.f; // NDC depth below which foreground pixels have visible near-DoF blur (0 = none)
   inline std::atomic<float> onscreen_char_center_cm = 0.f; // Midpoint depth (cm) of on-screen cutscene characters for near shadow tile centering (0 = none)

   inline float GetNearBlurNdcZ()
   {
      return near_blur_ndc_z.load(std::memory_order_relaxed);
   }

   // From any thread. True in every event, also during those in the middle of play
   inline bool IsEventActive()
   {
      return event_active.load(std::memory_order_acquire);
   }

   // ------------------------------------------------------------------ Who is in the picture

   constexpr int kMaxCharacters = 64;
   constexpr float kReferenceHeight = 1080.f;
   constexpr float kHeadHeight = 135.f;                          // Above the ground. The game has no cheap bone to read, its own balloons also use a fixed height
   constexpr float kLowestHead = 95.f, kHighestHead = 150.f;     // Sitting, and standing tall
   constexpr float kScreenEdge = 0.92f, kScreenEdgeY = 0.74f, kMiddle = 0.65f; // X edge + 2.35:1 letterbox Y edge
   constexpr float kNearest = 40.f, kFarthest = 5000.f;
   constexpr float kSharp = 1.5f;                                // Pixels at 1080p that still look sharp
   constexpr float kMotivatedRackBlur = 2.2f;                    // Pixels at 1080p: only auto-rack to a new speaker when they are genuinely soft
   constexpr int kAutoMaxRacks = 2;                              // Cap automatic ping-pong racks per shot unless an override sets otherwise
   constexpr float kLowestAperture = 0.15f;                      // Of the protection of the others
   constexpr float kRackTime = 0.14f;

   struct Character
   {
      int id = -1;
      float position[3] = {};
   };

   struct Camera
   {
      bool valid = false;
      float eye[3] = {}, look[3] = {}, up[3] = { 0.f, 1.f, 0.f };
      float aspect = 16.f / 9.f;
   };

   struct Projected
   {
      int id = -1;
      float depth = 0.f, x = 0.f, y = 0.f; // Along the view direction, -1 to 1 of the picture (the sign of x doesn't matter)
      bool on_screen = false;
   };

   enum class Source : uint8_t { None, Authored, Override, Speaker, LookCharacter, CenterCharacter, GpuFallback, Live };
   inline const char* SourceName(Source source)
   {
      static constexpr const char* names[] = { "none", "authored", "override", "speaker", "look_char", "center_char", "gpu_fallback", "override" };
      return names[size_t(source)];
   }

   enum class FocusMode : uint8_t { Auto, CustomCm, Speaker, Center, Look, Deep, Char, Lock };
   struct Override
   {
      std::string event;      // Like "ce02_040"
      int event_id = -1;      // Or the number, if there is no name
      int sequence = -1, shot = -1; // -1: any
      int min_line = -1, max_line = -1; // Optional dialogue line range inside shot (shot:L, shot:L+, shot:L0-L1)
      FocusMode mode = FocusMode::Auto;
      float focus_cm = 0.f;
      int char_id = -1;       // For FocusMode::Char
      float aperture = -1.f;  // Negative: as it would be without this
      int max_racks = -1;     // >= 0: cap focus racks in this shot (-1 = default)
      float rack_sec = -1.f;  // > 0: custom focus rack time constant in seconds (-1 = default kRackTime)
   };

   inline float Dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
   inline bool Normalize(float v[3])
   {
      const float length = std::sqrt(Dot(v, v));
      if (!std::isfinite(length) || length < 1e-4f) return false;
      for (int i = 0; i < 3; i++) v[i] /= length;
      return true;
   }
   inline void Cross(const float a[3], const float b[3], float out[3])
   {
      out[0] = a[1] * b[2] - a[2] * b[1];
      out[1] = a[2] * b[0] - a[0] * b[2];
      out[2] = a[0] * b[1] - a[1] * b[0];
   }

   // Radius of the blur at 1080p, in pixels
   inline float Blur(float focus, float aperture, float tan_half_fov, float depth)
   {
      return std::fabs(1.f - focus / depth) * aperture * kReferenceHeight / (2.f * focus * tan_half_fov);
   }

   // Where the head is. We only know the feet, so it's the height between sitting and standing that is closest to the middle of the picture
   inline int Project(const Camera& camera, float tan_half_fov, const Character* characters, int count, Projected* out)
   {
      float forward[3], right[3], up[3];
      for (int i = 0; i < 3; i++) forward[i] = camera.look[i] - camera.eye[i];
      if (!camera.valid || !Normalize(forward)) return 0;
      Cross(forward, camera.up, right);
      if (!Normalize(right)) return 0;
      Cross(right, forward, up);
      const float aspect = camera.aspect > 0.4f && camera.aspect < 5.f ? camera.aspect : 16.f / 9.f;
      int written = 0;
      for (int i = 0; i < count && written < kMaxCharacters; i++)
      {
         float d[3];
         for (int k = 0; k < 3; k++) d[k] = characters[i].position[k] - camera.eye[k];
         Projected best;
         for (const float height : { kHeadHeight, kLowestHead, kHighestHead, 0.5f * (kLowestHead + kHeadHeight) })
         {
            const float head[3] = { d[0], d[1] + height, d[2] };
            const float depth = Dot(head, forward);
            if (!std::isfinite(depth) || depth <= 1.f) continue;
            const float y = Dot(head, up) / (depth * tan_half_fov);
            if (best.id >= 0 && std::fabs(y) >= std::fabs(best.y)) continue;
            // A standing head inside the 2.35:1 visible frame is the best guess; sitting only explains one outside it
            if (best.id >= 0 && std::fabs(best.y) < kScreenEdgeY) break;
            best = { characters[i].id, depth, Dot(head, right) / (depth * tan_half_fov * aspect), y, false };
         }
         if (best.id < 0) continue;
         best.on_screen = std::fabs(best.x) < kScreenEdge && std::fabs(best.y) < kScreenEdgeY && best.depth > kNearest && best.depth < kFarthest;
         out[written++] = best;
      }
      return written;
   }

   // What the artists use: 0.4 with long lenses, 0.5 with normal ones
   inline float LensAperture(float fov_degrees)
   {
      if (fov_degrees <= 17.f) return 0.4f;
      if (fov_degrees < 22.5f) return 0.4f + 0.1f * (fov_degrees - 17.f) / 5.5f;
      if (fov_degrees <= 35.f) return 0.5f;
      return 0.5f - 0.15f * std::clamp((fov_degrees - 35.f) / 25.f, 0.f, 1.f);
   }

   // ------------------------------------------------------------------ The focus of a frame

   struct Input
   {
      bool in_event = false, graded = false, enabled = true;
      float strength = 1.f;
      float native_focus = 0.f, native_aperture = 0.f, fov = 0.f; // Radians
      bool trust_look = true;          // The focus distance of the game is that to what the camera looks at
      Camera camera;
      const Character* characters = nullptr;
      int character_count = 0;
      int speaker = -1;
      uint32_t cut_serial = 0;         // Changes with every shot and event
      float dt = 1.f / 60.f;
      float gpu_focus = 0.f;           // Of this shot, 0: none
      const Override* change = nullptr;
      float live_focus = -1.f, live_aperture = -1.f;
   };

   struct Output
   {
      float focus = 0.f, aperture = 0.f;
      Source source = Source::None;
      bool want_gpu = false;
      int focus_id = -1;
   };

   // Follows a value without ever overshooting, and without a jump of its speed. Exact for any time step
   struct Damped
   {
      float value = 0.f, speed = 0.f;
      void Snap(float to) { value = to; speed = 0.f; }
      // Follows a value without ever overshooting, and without a jump of its speed. Exact for any time step
      void Follow(float to, float dt, float rack_time = kRackTime)
      {
         const float rate = 1.f / (std::max)(rack_time, 0.02f), offset = value - to, push = speed + rate * offset, fade = std::exp(-rate * dt);
         value = to + (offset + push * dt) * fade;
         speed = (speed - rate * push * dt) * fade;
      }
   };

   struct Solver
   {
      Damped focus, aperture;    // The focus is the logarithm of the distance: a rack looks the same near and far
      bool has_focus = false;    // In this shot
      int focus_id = -1;         // Who has it
      int racks_in_shot = 0;     // Focus transitions between distinct subjects in this shot
      Source source = Source::None;
      bool has_camera = false;
      uint32_t cut_serial = 0, cuts = 0;
      float eye[3] = {}, forward[3] = {}, fov = 0.f;

      void Reset()
      {
         has_focus = false;
         has_camera = false;
         focus_id = -1;
         racks_in_shot = 0;
         source = Source::None;
      }

      // A new shot: the script says so, or the camera is somewhere else
      bool IsCut(const Input& in)
      {
         float direction[3];
         for (int i = 0; i < 3; i++) direction[i] = in.camera.look[i] - in.camera.eye[i];
         const bool valid = in.camera.valid && Normalize(direction);
         bool cut = in.cut_serial != cut_serial || in.dt > 0.5f || !has_camera;
         if (valid && has_camera && !cut)
         {
            const float moved[3] = { in.camera.eye[0] - eye[0], in.camera.eye[1] - eye[1], in.camera.eye[2] - eye[2] };
            cut = Dot(moved, moved) > 80.f * 80.f || Dot(direction, forward) < 0.966f || std::fabs(in.fov - fov) > 0.2f * fov; // 15 degrees
         }
         cut_serial = in.cut_serial;
         if (valid)
         {
            std::memcpy(eye, in.camera.eye, sizeof(eye));
            std::memcpy(forward, direction, sizeof(forward));
         }
         fov = in.fov;
         has_camera = true;
         return cut;
      }
   };

   inline const Projected* FindId(const Projected* list, int count, int id)
   {
      for (int i = 0; i < count; i++)
         if (list[i].id == id && list[i].on_screen) return &list[i];
      return nullptr;
   }

   // Closest to the middle or to a third. The nearer one of two that are equally good
   inline const Projected* FindCentral(const Projected* list, int count)
   {
      const Projected* best = nullptr;
      float best_score = 1e9f;
      for (int i = 0; i < count; i++)
      {
         if (!list[i].on_screen) continue;
         const float x = std::fabs(list[i].x);
         const float score = (std::min)(x, std::fabs(x - 1.f / 3.f) + 0.1f) + 0.3f * std::fabs(list[i].y) + 0.15f * std::log(list[i].depth / 100.f);
         if (score < best_score) { best_score = score; best = &list[i]; }
      }
      return best;
   }

   inline const Projected* FindLookedAt(const Projected* list, int count, float distance)
   {
      const Projected* best = nullptr;
      float best_ratio = 0.15f;
      for (int i = 0; i < count; i++)
      {
         const float ratio = std::fabs(list[i].depth / distance - 1.f);
         if (list[i].on_screen && ratio <= best_ratio) { best_ratio = ratio; best = &list[i]; }
      }
      return best;
   }

   // Give unobstructed solo / intimate close-ups shallower painterly bokeh (0.58-0.72 at strength 1.0) while keeping wide/multi-subject shots balanced
   inline float CloseupBokehScale(float base_aperture, float goal, float tan_half_fov, const Projected* list, int count, int focus_id)
   {
      if (focus_id < 0 || goal <= 1.f || tan_half_fov <= 1e-4f) return base_aperture;
      for (int i = 0; i < count; i++)
         if (list[i].on_screen && list[i].id != focus_id && std::fabs(list[i].x) < kMiddle)
            return base_aperture;
      const float frame_h_cm = 2.f * goal * tan_half_fov;
      if (frame_h_cm >= 120.f) return base_aperture;
      const float t = std::clamp((120.f - frame_h_cm) / 55.f, 0.f, 1.f); // 0 at >=120 cm (medium/wide), 1 at <=65 cm (tight close-up)
      return (std::min)(base_aperture * (1.f + 0.55f * t), 0.72f);
   }

   // Stops down until everybody else in the middle of the picture is sharp enough. A shoulder at the edge may blur
   inline float ProtectOthers(float wanted, float lowest, float focus, float tan_half_fov, const Projected* list, int count, int focus_id)
   {
      float aperture = wanted;
      for (int i = 0; i < count; i++)
      {
         if (!list[i].on_screen || list[i].id == focus_id || std::fabs(list[i].x) >= kMiddle) continue;
         const float per_aperture = Blur(focus, 1.f, tan_half_fov, list[i].depth);
         if (per_aperture * aperture > kSharp) aperture = kSharp / per_aperture;
      }
      return (std::max)(aperture, (std::min)(wanted, lowest));
   }

   inline Output Solve(Solver& s, const Input& in)
   {
      Output out;
      out.focus = in.native_focus;
      out.aperture = in.native_aperture;
      const bool sane = std::isfinite(in.native_focus) && in.native_focus > 1.f && std::isfinite(in.native_aperture) && std::isfinite(in.fov) && in.fov > 0.02f && in.fov < 3.f;
      const bool ours = in.in_event && sane && in.enabled && (!in.graded || in.change);
      if (in.in_event && sane) out.source = Source::Authored;
      if (!ours) s.Reset();
      else
      {
         if (s.IsCut(in))
         {
            s.cuts++;
            s.has_focus = false;
            s.focus_id = -1;
            s.racks_in_shot = 0;
            s.source = Source::None;
         }
         const FocusMode mode = in.change ? in.change->mode : FocusMode::Auto;
         const bool keep_native = mode == FocusMode::Look || (mode == FocusMode::Auto && in.graded);
         const float tan_half_fov = std::tan(in.fov * 0.5f);
         Projected people[kMaxCharacters];
         const int count = Project(in.camera, tan_half_fov, in.characters, in.character_count, people);

         float goal = 0.f;
         float deep_aperture = -1.f;
         const int max_racks = (in.change && in.change->max_racks >= 0) ? in.change->max_racks
                             : (mode == FocusMode::Lock ? 0 : (mode == FocusMode::Speaker ? 999 : kAutoMaxRacks));
         if (mode == FocusMode::CustomCm) goal = in.change->focus_cm;
         else if (keep_native) goal = in.native_focus;
         else if (mode == FocusMode::Deep)
         {
            // Optical midpoint in 1/depth space across all central on-screen subjects so every subject stays equally sharp
            float d_min = 1e9f, d_max = 0.f;
            int central = 0;
            for (int i = 0; i < count; i++)
            {
               if (!people[i].on_screen || std::fabs(people[i].x) >= kScreenEdge) continue;
               if (std::fabs(people[i].x) < kMiddle)
               {
                  d_min = (std::min)(d_min, people[i].depth);
                  d_max = (std::max)(d_max, people[i].depth);
                  central++;
               }
            }
            if (central == 0)
            {
               for (int i = 0; i < count; i++)
               {
                  if (!people[i].on_screen) continue;
                  d_min = (std::min)(d_min, people[i].depth);
                  d_max = (std::max)(d_max, people[i].depth);
                  central++;
               }
            }
            if (central > 0 && d_max > 1.f)
            {
               goal = (2.f * d_min * d_max) / (d_min + d_max);
               const float base_ap = LensAperture(in.fov * 57.29578f) * std::clamp(in.strength, 0.f, 2.f);
               const float per_ap = (std::max)(Blur(goal, 1.f, tan_half_fov, d_min), Blur(goal, 1.f, tan_half_fov, d_max));
               deep_aperture = (per_ap > 1e-4f && per_ap * base_ap > kSharp) ? (kSharp / per_ap) : base_ap;
               s.focus_id = -1;
               s.source = Source::Override;
            }
         }
         else if (mode == FocusMode::Char)
         {
            if (const Projected* target = FindId(people, count, in.change->char_id))
            {
               goal = target->depth;
               s.focus_id = target->id;
               s.source = Source::Override;
            }
         }
         else
         {
            const Projected* current_subj = s.focus_id >= 0 ? FindId(people, count, s.focus_id) : nullptr;
            const Projected* speaker_subj = (mode == FocusMode::Center || (mode == FocusMode::Lock && s.has_focus)) ? nullptr : FindId(people, count, in.speaker);
            const Projected* target = nullptr;
            Source source = s.source;
            if (speaker_subj)
            {
               if (!s.has_focus || speaker_subj->id == s.focus_id || !current_subj)
               {
                  target = speaker_subj;
                  source = Source::Speaker;
               }
               else
               {
                  // Rack only when motivated: honor rack cap, skip edge shoulders, and don't ping-pong when the new speaker is already sharp
                  bool allow_rack = s.racks_in_shot < max_racks;
                  if (allow_rack && mode == FocusMode::Auto)
                  {
                     const float cur_focus = std::exp(s.focus.value);
                     const float cur_ap = (std::max)(s.aperture.value, kLowestAperture);
                     const float spk_blur = Blur(cur_focus, cur_ap, tan_half_fov, speaker_subj->depth);
                     allow_rack = std::fabs(speaker_subj->x) < 0.80f && spk_blur > kMotivatedRackBlur;
                  }
                  if (allow_rack)
                  {
                     s.racks_in_shot++;
                     target = speaker_subj;
                     source = Source::Speaker;
                  }
                  else
                  {
                     target = current_subj;
                     source = s.source;
                  }
               }
            }
            if (!target && current_subj)
            {
               target = current_subj;
               source = s.source;
            }
            const bool dummy_native_focus = !in.graded && std::fabs(in.native_focus - 500.f) < 2.5f;
            if (!target && (mode == FocusMode::Auto || mode == FocusMode::Lock) && in.trust_look && !dummy_native_focus)
            {
               target = FindLookedAt(people, count, in.native_focus);
               source = Source::LookCharacter;
            }
            if (!target && mode != FocusMode::Speaker)
            {
               target = FindCentral(people, count);
               source = Source::CenterCharacter;
            }
            if (target)
            {
               goal = target->depth;
               s.focus_id = target->id;
               s.source = source;
            }
            else if (mode == FocusMode::Auto && s.focus_id < 0)
            {
               out.want_gpu = true;
               if (in.gpu_focus > kNearest && in.gpu_focus < kFarthest)
               {
                  goal = in.gpu_focus;
                  s.source = Source::GpuFallback;
               }
            }
         }
         if (goal <= 0.f && s.has_focus) goal = std::exp(s.focus.value); // They left the picture: the focus stays where it was
         if (goal > 0.f)
         {
            float aperture;
            const bool authored_aperture = in.graded && (!in.change || in.change->aperture < 0.f) && mode != FocusMode::Deep;
            if (authored_aperture) aperture = in.native_aperture;
            else if (in.change && in.change->aperture >= 0.f) aperture = in.change->aperture;
            else if (deep_aperture >= 0.f) aperture = deep_aperture;
            else
            {
               const float amount = std::clamp(in.strength, 0.f, 2.f);
               const float base_ap = CloseupBokehScale(LensAperture(in.fov * 57.29578f), goal, tan_half_fov, people, count, s.focus_id) * amount;
               aperture = ProtectOthers(base_ap, kLowestAperture * (std::min)(amount, 1.f), goal, tan_half_fov, people, count, s.focus_id);
            }
            const float distance = std::log(goal);
            const float rack_time = (in.change && in.change->rack_sec > 0.f) ? in.change->rack_sec : kRackTime;
            if (!s.has_focus)
            {
               s.focus.Snap(distance);
               s.aperture.Snap(aperture);
               s.has_focus = true;
            }
            else
            {
               const float dt = std::clamp(in.dt, 0.f, 0.1f);
               s.focus.Follow(distance, dt, rack_time);
               s.aperture.Follow(aperture, dt, rack_time);
            }
            // What the artists animate has its own timing
            out.focus = keep_native && in.graded ? in.native_focus : std::exp(s.focus.value);
            out.aperture = authored_aperture ? in.native_aperture : (std::max)(s.aperture.value, 0.f);
            out.source = in.change ? Source::Override : s.source;
            out.focus_id = s.focus_id;
         }
         else if (in.change && in.change->aperture >= 0.f) // Nobody to focus on, but the aperture still counts
         {
            out.aperture = in.change->aperture;
            out.source = Source::Override;
         }
         else if (!in.graded) out.source = Source::None;
      }
      if (sane && (in.live_focus > 0.f || in.live_aperture >= 0.f))
      {
         if (in.live_focus > 0.f) out.focus = in.live_focus;
         if (in.live_aperture >= 0.f) out.aperture = in.live_aperture;
         out.source = Source::Live;
      }
      return out;
   }

   // ------------------------------------------------------------------ Events

   // Events that set an aperture in their script. All of their shots stay as they are
   constexpr std::string_view graded_events[] = {
      "ce01_030", "ce01_040", "ce01_050", "ce01_060", "ce02_010", "ce02_020", "ce02_030", "ce02_040", "ce02_050", "ce02_060", "ce02_065", "ce02_070", "ce02_080", "ce02_090",
      "ce03_010", "ce04_050", "ce04_060", "ce04_080", "ce05_010", "ce05_020", "ce05_030", "ce05_050", "ce05_070", "ce05_080", "ce05_090", "ce05_100", "ce05_130", "ce05_140",
      "ce08_100", "ce11_030", "ce11_080", "ce12_010", "em01_010", "em01_020", "em01_030", "em01_040", "em01_050", "em01_060", "em01_070", "em01_080", "em01_090", "em01_100",
      "fe08_160", "fe08_170", "te01_110", "te02_170", "te02_180", "te02_190", "te04_020", "te04_030", "te04_040", "te04_050", "te04_060", "te05_020", "xf01_010", "zp01_180", "zz01_030",
   };
   static_assert(std::size(graded_events) == 57);

   inline bool IsGradedName(std::string_view name)
   {
      return std::find(std::begin(graded_events), std::end(graded_events), name) != std::end(graded_events);
   }

   // "event/CE02/EVENT_CE02_040.ebd" to "ce02_040"
   inline std::string ShortEventName(std::string_view path)
   {
      if (const size_t slash = path.find_last_of("/\\"); slash != path.npos) path.remove_prefix(slash + 1);
      if (const size_t dot = path.find('.'); dot != path.npos) path = path.substr(0, dot);
      std::string name(path);
      for (char& c : name) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
      if (name.starts_with("event_")) name.erase(0, 6);
      return name;
   }

   // ------------------------------------------------------------------ Changes of single shots

   // Mistakes of the original that are certain. There are none: 83 graded shots have their closest character out of focus at 1080p, but the scripts only have the places where characters stand,
   // not what they do there, and many of the shots look at a hand, a phone, or somebody in front on purpose. Add only what was seen in the game
   inline const std::vector<Override>& BuiltinOverrides()
   {
      static const std::vector<Override>& list = *new std::vector<Override>();
      return list;
   }

   // One change per line, "#" starts a comment:  event sequence shot[:line|line+|l0-l1] focus aperture [racks=N] [rack_ms=M]
   //    event: name (ce02_040) or number.  sequence, shot: number, or * for all. Both are in the status of DevIPC, shots count from 0 in every event
   //    focus: auto, speaker, center, look (the game's), deep (all subjects sharp), lock (hold initial subject), char:<id>, or a distance in cm
   //    aperture: auto, or a number (0 is no blur).  optional extras: racks=0|1|2, rack_ms=140..1000
   inline bool ParseOverride(std::string line, Override& out)
   {
      if (const size_t comment = line.find('#'); comment != line.npos) line.resize(comment);
      std::string words[8];
      int count = 0;
      for (size_t i = 0; i < line.size();)
      {
         const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == ',' || c == ';'; };
         while (i < line.size() && blank(line[i])) i++;
         const size_t start = i;
         while (i < line.size() && !blank(line[i])) i++;
         if (i == start) continue;
         if (count == 8) return false;
         words[count++] = line.substr(start, i - start);
      }
      if (count < 5) return false;
      const auto number = [](const std::string& word, float& value)
      {
         char* end = nullptr;
         value = std::strtof(word.c_str(), &end);
         return !word.empty() && end == word.c_str() + word.size() && std::isfinite(value);
      };
      const auto index = [&](const std::string& word, int& value)
      {
         float v;
         if (word == "*") { value = -1; return true; }
         if (!number(word, v) || v < -1.f || v > 100000.f || v != std::floor(v)) return false;
         value = int(v);
         return true;
      };
      for (int i = 0; i < count; i++)
         for (char& c : words[i]) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
      out = {};
      float v;
      if (number(words[0], v)) { if (!index(words[0], out.event_id) || out.event_id < 0) return false; }
      else out.event = ShortEventName(words[0]);
      if (!index(words[1], out.sequence)) return false;
      if (const size_t colon = words[2].find(':'); colon != std::string::npos)
      {
         if (!index(words[2].substr(0, colon), out.shot)) return false;
         const std::string ls = words[2].substr(colon + 1);
         if (ls.empty()) return false;
         if (ls.back() == '+')
         {
            if (!index(ls.substr(0, ls.size() - 1), out.min_line) || out.min_line < 0) return false;
            out.max_line = -1;
         }
         else if (const size_t dash = ls.find('-'); dash != std::string::npos)
         {
            if (!index(ls.substr(0, dash), out.min_line) || !index(ls.substr(dash + 1), out.max_line) || out.min_line < 0 || out.max_line < out.min_line) return false;
         }
         else
         {
            if (!index(ls, out.min_line) || out.min_line < 0) return false;
            out.max_line = out.min_line;
         }
      }
      else if (!index(words[2], out.shot)) return false;

      if (words[3] == "auto") out.mode = FocusMode::Auto;
      else if (words[3] == "speaker") out.mode = FocusMode::Speaker;
      else if (words[3] == "center") out.mode = FocusMode::Center;
      else if (words[3] == "look") out.mode = FocusMode::Look;
      else if (words[3] == "deep") out.mode = FocusMode::Deep;
      else if (words[3] == "lock") out.mode = FocusMode::Lock;
      else if (words[3].rfind("char:", 0) == 0)
      {
         int cid = -1;
         if (!index(words[3].substr(5), cid) || cid < 0 || cid > 0x332) return false;
         out.mode = FocusMode::Char;
         out.char_id = cid;
      }
      else if (number(words[3], v) && v >= 1.f && v <= 100000.f) { out.mode = FocusMode::CustomCm; out.focus_cm = v; }
      else return false;

      if (words[4] == "auto") out.aperture = -1.f;
      else if (number(words[4], v) && v <= 20.f) out.aperture = v < 0.f ? -1.f : v;
      else return false;

      for (int i = 5; i < count; i++)
      {
         if (words[i].rfind("racks=", 0) == 0)
         {
            int mr = -1;
            if (!index(words[i].substr(6), mr) || mr < 0 || mr > 100) return false;
            out.max_racks = mr;
         }
         else if (words[i].rfind("rack_ms=", 0) == 0)
         {
            if (!number(words[i].substr(8), v) || v < 20.f || v > 5000.f) return false;
            out.rack_sec = v * 0.001f;
         }
         else return false;
      }
      return true;
   }

   inline std::vector<Override> ParseOverrides(std::istream& in, uint32_t* bad_lines = nullptr)
   {
      std::vector<Override> list;
      std::string line;
      while (std::getline(in, line))
      {
         if (line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
         const size_t first = line.find_first_not_of(" \t\r");
         if (first == line.npos || line[first] == '#') continue;
         Override change;
         if (ParseOverride(line, change)) list.push_back(std::move(change));
         else if (bad_lines) ++*bad_lines;
      }
      return list;
   }

   // The one that names the most: line range > shot > sequence. Of two that are equal, the later one
   inline const Override* FindOverride(const std::vector<Override>& list, std::string_view event, int event_id, int sequence, int shot, int line = -1)
   {
      const Override* best = nullptr;
      int best_rank = -1;
      for (const Override& change : list)
      {
         if (change.event.empty() ? change.event_id != event_id : change.event != event) continue;
         if ((change.sequence >= 0 && change.sequence != sequence) || (change.shot >= 0 && change.shot != shot)) continue;
         if (change.min_line >= 0)
         {
            if (line < change.min_line) continue;
            if (change.max_line >= 0 && line > change.max_line) continue;
         }
         const int rank = (change.min_line >= 0 ? (change.max_line >= 0 ? 8 : 4) : 0) + (change.shot >= 0 ? 2 : 0) + (change.sequence >= 0 ? 1 : 0);
         if (rank >= best_rank) { best_rank = rank; best = &change; }
      }
      return best;
   }

   // ------------------------------------------------------------------ The running game

   struct TelemetryChar
   {
      int id = -1;
      float x = 0.f, y = 0.f, depth = 0.f, blur_px = 0.f;
   };

   struct TelemetrySnapshot
   {
      bool in_event = false;
      int event_id = -1;
      std::string event_name;
      int sequence_id = -1, shot_index = -1, dialogue_line = -1, speaker_id = -1;
      bool is_graded = false;
      float script_aperture = -1.f; // What the script set last in this event, negative: nothing yet
      float native_L = 0.f, native_aperture = 0.f, fov_deg = 0.f;
      float applied_L = 0.f, applied_aperture = 0.f;
      const char* focus_source = "none";
      int focus_id = -1;
      int racks_in_shot = 0;
      bool lut_hook_ok = false, event_hook_ok = false;
      uint32_t cut_count = 0;
      int char_count = 0;
      bool same_thread = false;     // The table is made by the thread of the game
      uint32_t override_count = 0, override_errors = 0;
      float cam_eye[3] = {}, cam_look[3] = {};
      bool has_cam = false;
      std::vector<TelemetryChar> onscreen_chars;
   };

   constexpr int kEventCount = 0x6DE;
   constexpr uint32_t kCommandSequence = 0x77000001u, kCommandAperture = 0x750000A0u, kCommandShot = 0x74100014u;

   // What the thread of the game knows
   struct GameState
   {
      bool in_event = false;
      int event_id = -1, sequence = -1, shot = -1, line = -1, speaker = -1;
      bool graded_by_opcode = false;
      float script_aperture = -1.f;
      uint32_t cut_serial = 0;
      uintptr_t camera = 0; // S_CAMERA
      int character_count = 0;
      Character characters[kMaxCharacters];
   };

   using FnGetEventManager = void* (__fastcall*)(void*);
   using FnIsEventActive = uint8_t(__fastcall*)(void*);
   using FnCurrentEvent = void* (__fastcall*)(void*);

   struct State
   {
      safetyhook::MidHook lut_hook, event_hook, shot_hook, balloon_hook, pose_hook;
      uintptr_t base = 0, image_size = 0;
      FnGetEventManager get_event_manager = nullptr;
      FnIsEventActive is_event_active = nullptr;
      FnCurrentEvent current_event = nullptr;
      uint32_t present_count = 0;
      bool tried_overrides = false;
      std::string names[kEventCount];     // Written before the hooks run
      bool graded[kEventCount] = {};

      GameState live;                     // Only the thread of the game
      const void* last_shot_words = nullptr;
      uint32_t last_shot_sum = 0;
      std::atomic<uint32_t> game_thread = 0;
      std::atomic<uint64_t> last_tick_ms = 0;
      std::atomic<bool> reset_requested = false;

      std::mutex mutex;                   // Of all below. Only held to copy, never during a call of D3D11 or of the game
      GameState published;
      TelemetrySnapshot telemetry;
      std::shared_ptr<const std::vector<Override>> overrides;
      uint32_t override_errors = 0;
      std::string status = "Waiting for game frame...";

      std::mutex solver_mutex;            // The table is only made by one thread, this is for a second one that we don't know of
      Solver solver;
      int64_t last_qpc = 0;
   };

   inline State& Get()
   {
      static State& s = *new State();
      return s;
   }

   struct ActiveCallGuard
   {
      ActiveCallGuard() { active_calls.fetch_add(1, std::memory_order_acquire); }
      ~ActiveCallGuard() { active_calls.fetch_sub(1, std::memory_order_release); }
   };

   // The functions with __try only have plain data, as the compiler wants it. All of them read memory of the game that can be gone or half made
   template<typename T>
   inline T ReadAt(uintptr_t address) { return *reinterpret_cast<const T*>(address); }
   inline bool IsPointer(uintptr_t address) { return address >= 0x10000u && address < 0x7FFFFFFF0000u && (address & 7u) == 0u; }

   // A command is a std::vector<uint32_t>: the operation, then its arguments
   __declspec(noinline) inline bool ReadCommand(uintptr_t command, uint32_t& operation, int32_t& argument, const void*& words, uint32_t& sum)
   {
      __try
      {
         const uintptr_t begin = ReadAt<uintptr_t>(command), end = ReadAt<uintptr_t>(command + 8);
         if (begin < 0x10000u || end <= begin || end - begin > 0x10000u) return false;
         const auto* const list = reinterpret_cast<const uint32_t*>(begin);
         operation = list[0];
         argument = end - begin >= 8 ? int32_t(list[1]) : 0;
         words = list;
         sum = 0;
         if (operation == kCommandShot)
            for (size_t i = 0; i < (end - begin) / 4 && i < 32; i++) sum = sum * 16777619u ^ list[i];
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool ReadEventId(uintptr_t base, uintptr_t event, int& id)
   {
      __try
      {
         if (!IsPointer(event) || ReadAt<uintptr_t>(event) != base + 0x01282C88u) return false; // Vtable of Event
         id = ReadAt<int>(event + 0x30);
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool ReadBalloon(uintptr_t balloon, int& line, int& speaker)
   {
      __try
      {
         line = speaker = -1;
         const int state = ReadAt<int>(balloon + 0x710), current = ReadAt<int>(balloon + 0x714);
         if (current < 0 || state < 1 || state > 5) return true;
         const uintptr_t list = ReadAt<uintptr_t>(balloon + 0x6F0);
         if (!IsPointer(list)) return true;
         const uintptr_t begin = ReadAt<uintptr_t>(list), end = ReadAt<uintptr_t>(list + 8);
         constexpr uintptr_t size = 0x50;
         if (!IsPointer(begin) || end < begin || uintptr_t(current) >= (end - begin) / size) return true;
         line = current;
         const int id = ReadAt<int>(begin + current * size + 4);
         speaker = id >= 0 && id <= 0x332 ? id : -1;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // Characters with a loaded model that is shown
   __declspec(noinline) inline bool ReadCharacter(uintptr_t base, uintptr_t object, Character& out)
   {
      __try
      {
         if (!IsPointer(object)) return false;
         const uintptr_t vtable = ReadAt<uintptr_t>(object) - base;
         const bool player = vtable == 0x01371628u;
         if (!player && vtable != 0x01371388u && vtable != 0x01370798u) return false; // FMPlayer, FMNpc, FMEnemy
         const uintptr_t model = ReadAt<uintptr_t>(object + 0x10);
         if (!IsPointer(model) || ReadAt<uint8_t>(object + 0xE8) == 0) return false;
         // Of the model's virtual base: "shown" at 0x1FD (0xC3150), and the place where it is now at 0x50 (0x6A0380)
         const uintptr_t bases = ReadAt<uintptr_t>(model + 8);
         if (!IsPointer(bases)) return false;
         const intptr_t offset = ReadAt<int32_t>(bases + 4);
         if (offset < 0 || offset > 0x10000 || ReadAt<uint8_t>(model + offset + 0x1FD) == 0) return false;
         const auto* const position = reinterpret_cast<const float*>(model + offset + 0x50);
         for (int i = 0; i < 3; i++)
         {
            if (!std::isfinite(position[i]) || std::fabs(position[i]) > 1e6f) return false;
            out.position[i] = position[i];
         }
         out.id = player ? 0 : ReadAt<int>(object + 0xA0); // The script calls the player 0
         return out.id >= 0 && out.id <= 0x332;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline bool ReadList(uintptr_t container, uintptr_t offset, uintptr_t& begin, uintptr_t& count)
   {
      __try
      {
         begin = ReadAt<uintptr_t>(container + offset);
         const uintptr_t end = ReadAt<uintptr_t>(container + offset + 8);
         count = IsPointer(begin) && end > begin ? (end - begin) / 8 : 0;
         return count > 0 && count <= 1024;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   __declspec(noinline) inline uintptr_t ReadPointer(uintptr_t address)
   {
      __try { const uintptr_t value = ReadAt<uintptr_t>(address); return IsPointer(value) ? value : 0; }
      __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
   }

   inline int ReadCharacters(uintptr_t base, Character* out)
   {
      const uintptr_t container = ReadPointer(base + 0x01B6FEE8u);
      if (!container) return 0;
      int count = 0;
      if (ReadCharacter(base, ReadPointer(container + 0x10), out[count])) count++;
      for (const uintptr_t offset : { 0x18u, 0x58u, 0x98u })
      {
         uintptr_t begin, size;
         if (!ReadList(container, offset, begin, size)) continue;
         for (uintptr_t i = 0; i < size && count < kMaxCharacters; i++)
         {
            Character c;
            if (!ReadCharacter(base, ReadPointer(begin + i * 8), c)) continue;
            if (std::none_of(out, out + count, [&](const Character& other) { return other.id == c.id; })) out[count++] = c;
         }
      }
      return count;
   }

   // What the picture is really taken with, after "CameraTools" changed it
   __declspec(noinline) inline bool ReadCamera(uintptr_t address, Camera& out)
   {
      __try
      {
         if (address < 0x10000u) return false;
         const auto* const f = reinterpret_cast<const float*>(address);
         for (int i = 0; i < 3; i++)
         {
            out.eye[i] = f[4 + i];
            out.look[i] = f[8 + i];
            out.up[i] = f[12 + i];
            if (!std::isfinite(out.eye[i]) || !std::isfinite(out.look[i]) || !std::isfinite(out.up[i])) return false;
         }
         out.aspect = f[0x14C / 4];
         out.valid = true;
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   // Same checks as CameraTools::IsNativeCutscene
   __declspec(noinline) inline bool AskEvents(uintptr_t base, FnGetEventManager get_manager, FnIsEventActive is_active, FnCurrentEvent current, uintptr_t& event)
   {
      __try
      {
         event = 0;
         const uintptr_t app = ReadAt<uintptr_t>(base + 0x0187F358u);
         if (!app || !ReadAt<uintptr_t>(app + 0x20)) return false;
         void* const manager = get_manager(reinterpret_cast<void*>(app));
         if (!manager || !ReadAt<uintptr_t>(reinterpret_cast<uintptr_t>(manager) + 8) || is_active(manager) == 0) return false;
         event = reinterpret_cast<uintptr_t>(current(manager));
         return true;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   inline void SetEvent(GameState& g, int id)
   {
      if (g.event_id == id) return;
      g.event_id = id;
      g.sequence = g.shot = -1;
      g.graded_by_opcode = false;
      g.script_aperture = -1.f;
      g.cut_serial++;
   }

   inline void RequestReset()
   {
      auto& s = Get();
      s.reset_requested.store(true, std::memory_order_release);
      const std::lock_guard lock(s.mutex);
      SetEvent(s.published, -1);
      s.published.line = s.published.speaker = -1;
   }

   inline void ConsumeReset(State& s)
   {
      if (!s.reset_requested.exchange(false, std::memory_order_acq_rel)) return;
      SetEvent(s.live, -1);
      s.live.line = s.live.speaker = -1;
      s.last_shot_words = nullptr;
      const std::lock_guard lock(s.mutex);
      s.published = s.live;
   }

   // On the thread of the game. "camera" is 0 if it isn't known
   inline void Tick(State& s, uintptr_t camera)
   {
      ConsumeReset(s);
      GameState& g = s.live;
      if (camera) g.camera = camera;
      uintptr_t event = 0;
      const bool active = AskEvents(s.base, s.get_event_manager, s.is_event_active, s.current_event, event);
      if (active)
      {
         // Event::Exec already told which one runs. This is only for one that did nothing yet
         int id;
         if (g.event_id < 0 && ReadEventId(s.base, event, id) && id >= 0 && id < kEventCount) SetEvent(g, id);
         g.character_count = ReadCharacters(s.base, g.characters);
      }
      else if (g.in_event || g.event_id >= 0)
      {
         SetEvent(g, -1);
         g.line = g.speaker = -1;
         g.character_count = 0;
         s.last_shot_words = nullptr;
      }
      g.in_event = active;
      s.last_tick_ms.store(GetTickCount64(), std::memory_order_relaxed);
      {
         const std::lock_guard lock(s.mutex);
         s.published = g;
      }
      event_active.store(active, std::memory_order_release);
   }

   inline void OnPoseHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      s.game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
      Tick(s, ctx.rcx);
   }

   inline void OnEventHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      ConsumeReset(s);
      uint32_t operation, sum;
      int32_t argument;
      const void* words;
      if (!ReadCommand(ctx.rdx, operation, argument, words, sum)) return;
      int id = -1;
      if (!ReadEventId(s.base, ctx.rcx, id) || id < 0 || id >= kEventCount) return;
      SetEvent(s.live, id);
      if (operation == kCommandSequence) s.live.sequence = argument;
      else if (operation == kCommandAperture)
      {
         s.live.script_aperture = argument / 100.f;
         if (argument > 0) s.live.graded_by_opcode = true;
      }
   }

   inline void OnShotHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      ConsumeReset(s);
      uint32_t operation, sum;
      int32_t argument;
      const void* words;
      if (!ReadCommand(ctx.rdx, operation, argument, words, sum)) return;
      if (operation != kCommandShot)
      {
         s.last_shot_words = nullptr;
         return;
      }
      if (words == s.last_shot_words && sum == s.last_shot_sum) return; // The same command, asked again until it's done
      s.last_shot_words = words;
      s.last_shot_sum = sum;
      s.live.shot++;
      s.live.cut_serial++;
   }

   inline void OnBalloonHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto& s = Get();
      ConsumeReset(s);
      int line, speaker;
      if (!ReadBalloon(ctx.rcx, line, speaker)) return;
      s.live.line = line;
      s.live.speaker = speaker;
   }

   inline float SecondsSince(int64_t& last)
   {
      LARGE_INTEGER now = {}, frequency = {};
      QueryPerformanceCounter(&now);
      QueryPerformanceFrequency(&frequency);
      const float seconds = last != 0 && frequency.QuadPart > 0 ? float(double(now.QuadPart - last) / double(frequency.QuadPart)) : 1.f;
      last = now.QuadPart;
      return seconds;
   }

   // Behind the call that got the size of the output, before anything reads the numbers
   inline void OnLutHook(safetyhook::Context& ctx)
   {
      const ActiveCallGuard guard;
      auto* const stack = reinterpret_cast<uint8_t*>(ctx.rsp);
      auto& height = *reinterpret_cast<int32_t*>(stack + 0x50);
      auto& focus = *reinterpret_cast<float*>(stack + 0x44);
      auto& aperture = *reinterpret_cast<float*>(stack + 0x68);
      const float fov = *reinterpret_cast<const float*>(stack + 0x70);
#ifndef BR_CUTSCENE_FOCUS_TEST
      if (fix_4k_dof_scale && DepthOfField::enabled && OpaqueAlpha::enabled && height > 0) height = int32_t(kReferenceHeight);
#else
      if (fix_4k_dof_scale && height > 0) height = int32_t(kReferenceHeight);
#endif
      near_cm.store(*reinterpret_cast<const float*>(stack + 0x7C), std::memory_order_relaxed);
      far_cm.store(*reinterpret_cast<const float*>(stack + 0x5C), std::memory_order_relaxed);

      auto& s = Get();
      const uint32_t game_thread = s.game_thread.load(std::memory_order_relaxed);
      const bool same_thread = game_thread != 0 && game_thread == GetCurrentThreadId();
      if (same_thread && s.live.in_event) Tick(s, 0); // The newest places. Any other thread uses those of the last pose
      GameState g;
      std::shared_ptr<const std::vector<Override>> overrides;
      {
         const std::lock_guard lock(s.mutex);
         g = s.published;
         overrides = s.overrides;
      }
      const bool known = g.event_id >= 0 && g.event_id < kEventCount;
      const std::string_view name = known ? std::string_view(s.names[g.event_id]) : std::string_view();
      const bool in_event = g.in_event && event_active.load(std::memory_order_acquire);

      Input in;
      in.in_event = in_event;
      in.graded = g.graded_by_opcode || (known && s.graded[g.event_id]);
      in.enabled = enabled;
      in.strength = strength;
      in.native_focus = focus;
      in.native_aperture = aperture;
      in.fov = fov;
      in.trust_look = !free_cam_active.load(std::memory_order_relaxed);
      if (in_event) ReadCamera(g.camera, in.camera);
      in.characters = g.characters;
      in.character_count = g.character_count;
      in.speaker = g.speaker;
      in.cut_serial = g.cut_serial;
      in.live_focus = live_focus_cm.load(std::memory_order_relaxed);
      in.live_aperture = live_aperture.load(std::memory_order_relaxed);
      if (in_event)
      {
         if (overrides) in.change = FindOverride(*overrides, name, g.event_id, g.sequence, g.shot, g.line);
         if (!in.change) in.change = FindOverride(BuiltinOverrides(), name, g.event_id, g.sequence, g.shot, g.line);
      }
      Output out;
      int racks_in_shot = 0;
      {
         const std::lock_guard lock(s.solver_mutex);
         in.dt = SecondsSince(s.last_qpc);
         if (gpu_focus_cut.load(std::memory_order_acquire) == s.solver.cuts) in.gpu_focus = gpu_focus_cm.load(std::memory_order_relaxed);
         const uint32_t cuts = s.solver.cuts;
         out = Solve(s.solver, in);
         racks_in_shot = s.solver.racks_in_shot;
         if (s.solver.cuts != cuts) cut_count.store(s.solver.cuts, std::memory_order_release);
      }
      want_gpu_focus.store(out.want_gpu, std::memory_order_release);
      if (out.focus != focus || out.aperture != aperture) draws.fetch_add(1, std::memory_order_relaxed);
      TelemetrySnapshot t;
      t.in_event = in_event;
      t.event_id = g.event_id;
      t.event_name = name;
      t.sequence_id = g.sequence;
      t.shot_index = g.shot;
      t.dialogue_line = g.line;
      t.speaker_id = g.speaker;
      t.is_graded = in_event && in.graded;
      t.script_aperture = g.script_aperture;
      t.native_L = focus;
      t.native_aperture = aperture;
      t.fov_deg = fov * 57.29578f;
      t.applied_L = out.focus;
      t.applied_aperture = out.aperture;
      t.focus_source = SourceName(out.source);
      t.focus_id = out.focus_id;
      t.racks_in_shot = racks_in_shot;
      t.char_count = g.character_count;
      t.same_thread = same_thread;
      t.has_cam = in.camera.valid;
      if (in.camera.valid)
      {
         std::memcpy(t.cam_eye, in.camera.eye, sizeof(t.cam_eye));
         std::memcpy(t.cam_look, in.camera.look, sizeof(t.cam_look));
      }
      focus = out.focus;
      aperture = out.aperture;
      // Compute the exact NDC depth where near-field DoF reaches >= 0.65 px blur (at 1080p ref height):
      // closer than this, faded outlines, wispy hair, and sheer cloth must write foreground depth so DoF blurs them cleanly.
      float z_near = 0.f;
      const float zn = near_cm.load(std::memory_order_relaxed);
      const float zf = far_cm.load(std::memory_order_relaxed);
      const float tan_half = (fov > 0.01f && fov < 3.0f) ? std::tan(fov * 0.5f) : 0.f;
      if (aperture > 0.001f && focus > 1.f && tan_half > 1e-4f && zn > 0.f && zf > zn)
      {
         const float k = aperture * kReferenceHeight / (2.f * focus * tan_half);
         if (k > 1e-4f)
         {
            const float d_near = focus / (1.f + 0.65f / k);
            if (d_near > zn)
               z_near = std::clamp((zf / (zf - zn)) * (1.f - zn / d_near), 0.f, 1.f);
         }
      }
      near_blur_ndc_z.store(z_near, std::memory_order_relaxed);
      float char_center_cm = 0.f;
      if (in_event && in.camera.valid && in.character_count > 0 && std::isfinite(fov) && fov > 0.02f && fov < 3.f)
      {
         Projected people[kMaxCharacters];
         const int count = Project(in.camera, tan_half, in.characters, in.character_count, people);
         float min_d = 1e9f;
         for (int i = 0; i < count; i++)
         {
            if (people[i].on_screen && people[i].depth > 20.f && people[i].depth < 2500.f)
               min_d = (std::min)(min_d, people[i].depth);
            if (people[i].on_screen)
            {
               const float b = (aperture > 0.001f && focus > 1.f && tan_half > 1e-4f) ? Blur(focus, aperture, tan_half, people[i].depth) : 0.f;
               t.onscreen_chars.push_back({ people[i].id, people[i].x, people[i].y, people[i].depth, b });
            }
         }
         std::sort(t.onscreen_chars.begin(), t.onscreen_chars.end(), [](const TelemetryChar& a, const TelemetryChar& b) { return a.depth < b.depth; });
         if (t.onscreen_chars.size() > 8u) t.onscreen_chars.resize(8u);
         if (min_d < 2500.f)
         {
            float max_d = min_d;
            for (int i = 0; i < count; i++)
               if (people[i].on_screen && people[i].depth >= min_d && people[i].depth <= min_d + 180.f)
                  max_d = (std::max)(max_d, people[i].depth);
            char_center_cm = 0.5f * (min_d + max_d);
         }
      }
      onscreen_char_center_cm.store(char_center_cm, std::memory_order_relaxed);
      const std::lock_guard lock(s.mutex);
      s.telemetry = std::move(t);
   }

   inline TelemetrySnapshot GetTelemetry()
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      TelemetrySnapshot t = s.telemetry;
      t.in_event = t.in_event && IsEventActive();
      t.lut_hook_ok = lut_hook_ok.load();
      t.event_hook_ok = event_hook_ok.load();
      t.cut_count = cut_count.load();
      t.override_count = s.overrides ? uint32_t(s.overrides->size()) : 0u;
      t.override_errors = s.override_errors;
      return t;
   }

   inline std::string GetStatus()
   {
      auto& s = Get();
      const std::lock_guard lock(s.mutex);
      return s.status;
   }

   // The names of all events are in the exe. False if this is another table
   __declspec(noinline) inline bool CopyEventPath(uintptr_t base, uintptr_t image_size, int id, char* out, size_t size)
   {
      __try
      {
         const uintptr_t text = ReadAt<uintptr_t>(base + 0x0183DF90u + id * 8u);
         if (text < base || text >= base + image_size - size) return false;
         std::memcpy(out, reinterpret_cast<const char*>(text), size - 1);
         out[size - 1] = 0;
         return std::memcmp(out, "event/", 6) == 0;
      }
      __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
   }

   inline bool Matches(const uint8_t* address, const uint8_t* expected, size_t size)
   {
      MEMORY_BASIC_INFORMATION info = {};
      if (VirtualQuery(address, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
      if (size > uintptr_t(info.BaseAddress) + info.RegionSize - uintptr_t(address)) return false;
      return std::memcmp(address, expected, size) == 0;
   }

   inline bool Hook(safetyhook::MidHook& hook, uint8_t* address, safetyhook::MidHookFn function)
   {
      auto result = safetyhook::MidHook::create(address, function, safetyhook::MidHook::StartDisabled);
      if (!result) return false;
      hook = std::move(*result);
      if (hook.enable()) return true;
      hook = {};
      return false;
   }

   // Every hook replaces exactly one instruction of 5 bytes, and nothing jumps into it
   inline bool InstallAt(uint8_t* base, uintptr_t image_size)
   {
      auto& s = Get();
      s.base = reinterpret_cast<uintptr_t>(base);
      s.image_size = image_size;
      // 0xCEAB4A: call GetTargetSize (writes the height to [rsp+0x50]); mov eax, 8; imul rax, rax, 0; mov rcx, [rsp+0x130]
      static constexpr uint8_t kLut[20] = { 0xE8, 0x01, 0xF7, 0xDE, 0xFF, 0xB8, 0x08, 0x00, 0x00, 0x00, 0x48, 0x6B, 0xC0, 0x00, 0x48, 0x8B, 0x8C, 0x24, 0x30, 0x01 };
      // 0xCEACC1: cvtsi2ss xmm0, [rsp+0x50]; movss xmm1, [rsp+0x68]; mulss xmm1, xmm0
      static constexpr uint8_t kLutRead[16] = { 0xF3, 0x0F, 0x2A, 0x44, 0x24, 0x50, 0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x68, 0xF3, 0x0F, 0x59, 0xC8 };
      static constexpr uint8_t kExec[18] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x81, 0xEC, 0xD0, 0x0F, 0x00, 0x00 };
      static constexpr uint8_t kShot[19] = { 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x48, 0x81, 0xEC, 0x88, 0x03, 0x00, 0x00 };
      static constexpr uint8_t kBalloon[23] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x44, 0x24, 0x50, 0x83, 0xB8, 0x14, 0x07, 0x00, 0x00, 0x00, 0x0F, 0x8C };
      static constexpr uint8_t kPose[54] = {
         0x4C, 0x89, 0x4C, 0x24, 0x20, 0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x48,
         0x8D, 0x44, 0x24, 0x20, 0x48, 0x8B, 0xF8, 0x48, 0x8B, 0x74, 0x24, 0x58, 0xB9, 0x10, 0x00, 0x00, 0x00, 0xF3, 0xA4, 0xF3, 0x0F, 0x10, 0x05, 0x0E, 0xD9, 0x06, 0x01
      };
      static constexpr uint8_t kAppManager[8] = { 0x48, 0x8B, 0x05, 0x91, 0x1B, 0x7B, 0x01, 0xC3 };
      static constexpr uint8_t kEventManager[24] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x44, 0x24, 0x30, 0x48, 0x8B, 0x48, 0x20, 0xE8, 0x1D, 0x74, 0x95, 0xFF, 0x48 };
      static constexpr uint8_t kIsActive[24] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0xC6, 0x44, 0x24, 0x20, 0x00, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x48, 0x08, 0xE8 };
      static constexpr uint8_t kCurrent[28] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x83, 0xEC, 0x38, 0x48, 0xC7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x44, 0x24, 0x40, 0x48, 0x8B, 0x48, 0x08, 0xE8 };
      static constexpr uint8_t kEventId[14] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0x24, 0x08, 0x8B, 0x40, 0x30, 0xC3 };
      static constexpr uint8_t kContainer[8] = { 0x48, 0x8B, 0x05, 0x31, 0x6F, 0x7B, 0x01, 0xC3 };
      static constexpr uint8_t kShown[32] = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0x24, 0x08, 0x48, 0x8B, 0x40, 0x08, 0x48, 0x63, 0x40, 0x04, 0x48, 0x8B, 0x4C, 0x24, 0x08, 0x0F, 0xB6, 0x84, 0x01, 0xFD, 0x01, 0x00, 0x00, 0xC3 };

      bool names_ok = true;
      for (int id = 0; id < kEventCount && names_ok; id++)
      {
         char path[80];
         names_ok = CopyEventPath(s.base, image_size, id, path, sizeof(path));
         if (names_ok) s.names[id] = ShortEventName(path);
         s.graded[id] = names_ok && IsGradedName(s.names[id]);
      }
      const bool getters = names_ok &&
                           Matches(base + 0x000CD7C0u, kAppManager, sizeof(kAppManager)) && Matches(base + 0x006D6E60u, kEventManager, sizeof(kEventManager)) &&
                           Matches(base + 0x005DB8A0u, kIsActive, sizeof(kIsActive)) && Matches(base + 0x005DB810u, kCurrent, sizeof(kCurrent)) &&
                           Matches(base + 0x0059F4B0u, kEventId, sizeof(kEventId)) && Matches(base + 0x003B8FB0u, kContainer, sizeof(kContainer)) &&
                           Matches(base + 0x000C3150u, kShown, sizeof(kShown));
      bool events = false, shots = false, balloons = false;
      if (getters && Matches(base + 0x005A01C0u, kExec, sizeof(kExec)) && Matches(base + 0x000B3320u, kPose, sizeof(kPose)))
      {
         s.get_event_manager = reinterpret_cast<FnGetEventManager>(base + 0x006D6E60u);
         s.is_event_active = reinterpret_cast<FnIsEventActive>(base + 0x005DB8A0u);
         s.current_event = reinterpret_cast<FnCurrentEvent>(base + 0x005DB810u);
         // Without the script we can't tell flat shots that are meant to be flat, so it's both or none
         events = Hook(s.event_hook, base + 0x005A01C0u, OnEventHook) && Hook(s.pose_hook, base + 0x000B3320u, OnPoseHook);
         if (!events) { s.event_hook = {}; s.pose_hook = {}; }
      }
      if (events && Matches(base + 0x0086FBC0u, kShot, sizeof(kShot))) shots = Hook(s.shot_hook, base + 0x0086FBC0u, OnShotHook);
      if (events && Matches(base + 0x00311930u, kBalloon, sizeof(kBalloon))) balloons = Hook(s.balloon_hook, base + 0x00311930u, OnBalloonHook);
      const bool lut = Matches(base + 0x00CEAB4Au, kLut, sizeof(kLut)) && Matches(base + 0x00CEACC1u, kLutRead, sizeof(kLutRead)) && Hook(s.lut_hook, base + 0x00CEAB4Fu, OnLutHook);
      lut_hook_ok.store(lut, std::memory_order_release);
      event_hook_ok.store(events, std::memory_order_release);
      shot_hook_ok.store(shots, std::memory_order_release);
      balloon_hook_ok.store(balloons, std::memory_order_release);
      const std::lock_guard lock(s.mutex);
      s.status = lut && events && shots && balloons ? "Active" : !lut ? "Table not hooked (disabled safely)" : !events ? "Only the 1080p table, events not hooked" : "Active, without shots or speakers";
      return lut && events;
   }

   // Next to the addon, or else next to the game
   inline void LoadOverrides()
   {
      auto& s = Get();
      std::vector<Override> list;
      uint32_t errors = 0;
      HMODULE module = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&enabled), &module);
      for (const HMODULE from : { module, HMODULE(nullptr) })
      {
         wchar_t path[MAX_PATH] = {};
         const DWORD length = GetModuleFileNameW(from, path, MAX_PATH);
         if (length == 0 || length >= MAX_PATH) continue;
         std::ifstream file(std::filesystem::path(path).parent_path() / L"Luma-BlueReflection-CutsceneDoF.txt");
         if (!file) continue;
         list = ParseOverrides(file, &errors);
         break;
      }
      auto shared = std::make_shared<const std::vector<Override>>(std::move(list));
      const std::lock_guard lock(s.mutex);
      s.overrides = std::move(shared);
      s.override_errors = errors;
   }

   // Once per present
   inline void OnPresent(bool free_cam)
   {
      auto& s = Get();
      free_cam_active.store(free_cam, std::memory_order_relaxed);
      if (!s.tried_overrides || reload_overrides.exchange(false))
      {
         s.tried_overrides = true;
         LoadOverrides();
      }
      if (!installed.load(std::memory_order_acquire))
      {
         if (++s.present_count < 32) return; // Until SteamStub has unpacked the code
         installed.store(true, std::memory_order_release);
         auto* const exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
         if (!exe)
         {
            const std::lock_guard lock(s.mutex);
            s.status = "Inactive (non-game host)";
            return;
         }
         const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(exe + reinterpret_cast<const IMAGE_DOS_HEADER*>(exe)->e_lfanew);
         InstallAt(exe, nt->OptionalHeader.SizeOfImage);
         return;
      }
      // No camera of an event for a while: a battle or a loading screen. Only the thread of the game may ask it, any other one has to assume that the event is over
      if (!event_hook_ok.load(std::memory_order_acquire)) return;
      const uint64_t last = s.last_tick_ms.load(std::memory_order_relaxed);
      if (last != 0 && GetTickCount64() - last > 500u)
      {
         if (s.game_thread.load(std::memory_order_relaxed) == GetCurrentThreadId()) Tick(s, 0);
         else event_active.store(false, std::memory_order_release);
      }
   }

   inline void Shutdown(bool process_terminating = false)
   {
      if (process_terminating) return;
      auto& s = Get();
      for (safetyhook::MidHook* const hook : { &s.lut_hook, &s.event_hook, &s.shot_hook, &s.balloon_hook, &s.pose_hook })
         if (*hook) (void)hook->disable();
      const uint64_t deadline = GetTickCount64() + 50u;
      while (active_calls.load(std::memory_order_acquire) != 0u && GetTickCount64() < deadline)
         Sleep(0);
      for (safetyhook::MidHook* const hook : { &s.lut_hook, &s.event_hook, &s.shot_hook, &s.balloon_hook, &s.pose_hook }) *hook = {};
      lut_hook_ok.store(false, std::memory_order_release);
      event_hook_ok.store(false, std::memory_order_release);
      shot_hook_ok.store(false, std::memory_order_release);
      balloon_hook_ok.store(false, std::memory_order_release);
      event_active.store(false, std::memory_order_release);
   }

#ifndef BR_CUTSCENE_FOCUS_TEST
   // ------------------------------------------------------------------ Characters that the game doesn't list
   // For shots of an event without focus where nobody known is in the picture. The stencil tells characters from the scene, and the graphics card measures how far away most of them is, close to the middle.
   // The result is read back when it's done, usually in the next frame. Nothing ever waits for it, and nothing runs in any other shot.

   constexpr UINT depth_slot = 5; // Of the shadow mask pass
   constexpr UINT focus_bins = 256, result_offset = focus_bins * 4, result_size = 16;

   // Belongs to the device, see "GameDeviceData"
   struct DeviceState
   {
      struct Readback
      {
         com_ptr<ID3D11Buffer> buffer;
         std::atomic<uint32_t> cut = 0;
         std::atomic<uint32_t> serial = 0;
         std::atomic<bool> pending = false;
         uint32_t stale_polls = 0;
      };
      com_ptr<ID3D11Buffer> settings, bins;
      com_ptr<ID3D11UnorderedAccessView> bins_uav;
      Readback readbacks[3];
      uint32_t write_next = 0;
      uint32_t read_next = 0;
      uint32_t next_serial = 1;
   };

   inline void RegisterShaders()
   {
      constexpr auto type = reshade::api::pipeline_subobject_type::compute_shader;
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Cutscene Focus Depths"), ShaderDefinition{ "Luma_BR_CutsceneFocus", type, nullptr, "main", { { "STEP", "0" } } });
      native_shaders_definitions.emplace(CompileTimeStringHash("BR Cutscene Focus Find"), ShaderDefinition{ "Luma_BR_CutsceneFocus", type, nullptr, "main", { { "STEP", "2" } } });
   }

   inline bool Create(ID3D11Device* device, ID3D11DeviceContext* context, DeviceState& state)
   {
      if (state.bins_uav) return true;
      const CD3D11_BUFFER_DESC settings_desc(16, D3D11_BIND_CONSTANT_BUFFER);
      const CD3D11_BUFFER_DESC bins_desc(result_offset + result_size, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
      const CD3D11_BUFFER_DESC staging_desc(result_size, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
      state.settings = nullptr;
      state.bins = nullptr;
      state.bins_uav = nullptr;
      for (auto& readback : state.readbacks)
      {
         readback.buffer = nullptr;
         readback.cut.store(0, std::memory_order_relaxed);
         readback.serial.store(0, std::memory_order_relaxed);
         readback.pending.store(false, std::memory_order_relaxed);
         readback.stale_polls = 0;
      }
      state.write_next = 0;
      state.read_next = 0;
      state.next_serial = 1;
      if (FAILED(device->CreateBuffer(&settings_desc, nullptr, &state.settings)) || FAILED(device->CreateBuffer(&bins_desc, nullptr, &state.bins))) return false;
      for (auto& readback : state.readbacks)
         if (FAILED(device->CreateBuffer(&staging_desc, nullptr, &readback.buffer))) return false;
      const CD3D11_UNORDERED_ACCESS_VIEW_DESC view(state.bins.get(), DXGI_FORMAT_R32_TYPELESS, 0, bins_desc.ByteWidth / 4, D3D11_BUFFER_UAV_FLAG_RAW);
      if (FAILED(device->CreateUnorderedAccessView(state.bins.get(), &view, &state.bins_uav))) return false;
      const UINT zero[4] = {};
      context->ClearUnorderedAccessViewUint(state.bins_uav.get(), zero);
      return true;
   }

   // Harvests finished GPU fallback readbacks on the immediate context (called from OnPresent; never stalls)
   inline void PollGpuResults(ID3D11DeviceContext* immediate, DeviceState& state)
   {
      if (!immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
      for (uint32_t i = 0; i < std::size(state.readbacks); i++) // The oldest first
      {
         const uint32_t slot = (state.read_next + i) % uint32_t(std::size(state.readbacks));
         auto& readback = state.readbacks[slot];
         if (!readback.pending.load(std::memory_order_acquire) || !readback.buffer) continue;
         D3D11_MAPPED_SUBRESOURCE data;
         const HRESULT result = immediate->Map(readback.buffer.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
         if (result == DXGI_ERROR_WAS_STILL_DRAWING) break;
         const uint32_t expected_cut = readback.cut.load(std::memory_order_relaxed);
         const uint32_t expected_serial = readback.serial.load(std::memory_order_relaxed);
         uint32_t words[4] = {};
         if (SUCCEEDED(result))
         {
            std::memcpy(words, data.pData, sizeof(words));
            immediate->Unmap(readback.buffer.get(), 0);
         }
         // On deferred contexts the command list may not have executed yet; wait until the GPU has written this dispatch's serial
         if (SUCCEEDED(result) && words[3] != expected_serial)
         {
            if (++readback.stale_polls < 6) break;
            readback.stale_polls = 0;
            readback.pending.store(false, std::memory_order_release);
            state.read_next = (slot + 1) % uint32_t(std::size(state.readbacks));
            continue;
         }
         readback.stale_polls = 0;
         readback.pending.store(false, std::memory_order_release);
         state.read_next = (slot + 1) % uint32_t(std::size(state.readbacks));
         if (FAILED(result)) continue;
         float focus = 0.f;
         std::memcpy(&focus, &words[0], sizeof(focus));
         gpu_focus_cm.store(std::isfinite(focus) ? focus : 0.f, std::memory_order_relaxed);
         gpu_focus_cut.store(expected_cut, std::memory_order_release);
         gpu_reads.fetch_add(1, std::memory_order_relaxed);
      }
   }

   // Before the shadow mask pass (runs on either deferred or immediate context)
   inline void FindCharacters(ID3D11Device* device, ID3D11DeviceContext* context, const DeviceData& device_data, DeviceState& state, Shadows::DeviceState& shadows_state)
   {
      if (!enabled || !want_gpu_focus.load(std::memory_order_acquire) || !IsEventActive() || !OpaqueAlpha::enabled) return;
      const com_ptr<ID3D11ComputeShader> depths = FindComputeShader(device_data, CompileTimeStringHash("BR Cutscene Focus Depths")), find = FindComputeShader(device_data, CompileTimeStringHash("BR Cutscene Focus Find"));
      const float zn = near_cm.load(std::memory_order_relaxed), zf = far_cm.load(std::memory_order_relaxed);
      com_ptr<ID3D11ShaderResourceView> depth;
      context->PSGetShaderResources(depth_slot, 1, &depth);
      if (!depths || !find || !depth || !(zn > 0.f && zf > zn) || !Create(device, context, state)) return;
      if (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) PollGpuResults(context, state);
      auto& readback = state.readbacks[state.write_next];
      if (readback.pending.load(std::memory_order_acquire)) return; // The graphics card is three frames behind, there will be another one
      // The stencil is in the depth buffer that is bound, or else in the one that the pass reads
      com_ptr<ID3D11RenderTargetView> targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> bound;
      context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &targets[0], &bound);
      com_ptr<ID3D11Resource> resource;
      Shadows::DeviceState::DepthViews* views = nullptr;
      if (bound)
      {
         bound->GetResource(&resource);
         views = Shadows::GetDepthViews(device, shadows_state, resource.get());
      }
      if (!views)
      {
         resource = nullptr;
         depth->GetResource(&resource);
         views = Shadows::GetDepthViews(device, shadows_state, resource.get());
      }
      com_ptr<ID3D11Texture2D> texture;
      if (!views || FAILED(resource->QueryInterface(&texture))) return;
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      const uint32_t dispatch_cut = cut_count.load(std::memory_order_acquire);
      const uint32_t dispatch_serial = state.next_serial ? state.next_serial++ : (state.next_serial = 2, 1u);
      const UINT width = desc.Width / 8, height = desc.Height / 8;
      struct { float offset, scale, count; uint32_t serial; } settings_data = { 1.f / zn, 1.f / zf - 1.f / zn, float(width * height), dispatch_serial };
      context->UpdateSubresource(state.settings.get(), 0, nullptr, &settings_data, 0, 0);

      context->OMSetRenderTargets(0, nullptr, nullptr); // The depth buffer is an input
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(context, device_data.uav_max_count);
      ID3D11ShaderResourceView* const inputs[2] = { depth.get(), views->stencil.get() };
      ID3D11UnorderedAccessView* const output = state.bins_uav.get();
      ID3D11UnorderedAccessView* const no_output = nullptr;
      ID3D11Buffer* const settings = state.settings.get();
      context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
      context->CSSetShaderResources(0, 2, inputs);
      context->CSSetConstantBuffers(0, 1, &settings);
      context->CSSetShader(depths.get(), nullptr, 0);
      context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
      context->CSSetShader(find.get(), nullptr, 0);
      context->Dispatch(1, 1, 1);
      context->CSSetUnorderedAccessViews(0, 1, &no_output, nullptr);
      compute_state.Restore(context);
      ID3D11RenderTargetView* restore[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) restore[i] = targets[i].get();
      context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, restore, bound.get());

      const CD3D11_BOX box(result_offset, 0, 0, result_offset + result_size, 1, 1);
      context->CopySubresourceRegion(readback.buffer.get(), 0, 0, 0, 0, state.bins.get(), 0, &box);
      readback.cut.store(dispatch_cut, std::memory_order_relaxed);
      readback.serial.store(dispatch_serial, std::memory_order_relaxed);
      readback.pending.store(true, std::memory_order_release);
      state.write_next = (state.write_next + 1) % uint32_t(std::size(state.readbacks));
      gpu_dispatches.fetch_add(1, std::memory_order_relaxed);
   }
#endif
}
