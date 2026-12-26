#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Pure, dependency-free camera follow-smoothing, orbit/wiggle & Free-Cam math kernel
// shared by live CameraTools (camera_tools.h) and deterministic unit tests (tests/camera_test.cpp).
namespace CameraMath
{
   // Time step for camera smoothing: exactly the one the game used to move this pose.
   // The game measures its step at the start of its frame. A present-to-present clock sees a missed vsync one frame later,
   // so smoothing by it lets the game walk 33 ms while the camera follows for 17 ms and the other way round a frame later:
   // up to 7 cm of shake, 40 pixels at 4K in the Courtyard.
   struct PoseClock
   {
      static constexpr float kMaxStep = 0.05005005f; // The game's own cap (exe+0x140E68C)

      struct Step
      {
         float dt = 0.f;
         bool repeat = false; // Another pose in the same game frame: redo it from the state at the frame's start, with this dt
      };

      bool has_tick = false;
      int64_t last_tick = 0;
      float frame_wall = 0.f; // Length of the current game frame
      float frame_dt = 0.f;   // Time its poses have covered so far

      // tick/freq: when the game started this frame (0 = unknown). native_dt: the step the game gave this camera (< 0 = unknown).
      Step Advance(int64_t tick, int64_t freq, float native_dt, float fallback_dt)
      {
         const bool valid = tick > 0 && freq > 0;
         const bool has_native = std::isfinite(native_dt) && native_dt >= 0.f;
         const float native = has_native ? (std::min)(native_dt, kMaxStep) : 0.f;
         if (valid && has_tick && tick == last_tick)
         {
            if (has_native) frame_dt = (std::min)(frame_dt + native, (std::max)(frame_wall, frame_dt)); // Sub-steps add up, repeats don't
            return { frame_dt, true };
         }
         if (valid && has_tick && tick > last_tick)
            frame_wall = float((std::min)(double(tick - last_tick) / double(freq), double(kMaxStep)));
         else
            frame_wall = has_native ? native : std::clamp(fallback_dt, 0.f, kMaxStep);
         has_tick = valid;
         last_tick = tick;
         frame_dt = has_native ? native : frame_wall;
         return { frame_dt, false };
      }
   };

   inline float WrapPi(float a)
   {
      while (a > 3.14159265f) a -= 6.2831853f;
      while (a < -3.14159265f) a += 6.2831853f;
      return a;
   }

   // The free-orbiting field camera (The Common) keeps no yaw of its own: each frame it takes the angle from its target to the
   // eye left in S_CAMERA, then adds the stick. Our smoothed eye lags the game's, so without this the game restarts from the
   // lagging angle every frame and full stick turns at about 13% speed at 60 fps, and slower still at higher frame rates.
   // Remembers what the game wrote and what we replaced it with, so the game can be given its own eye back.
   struct PoseFeedback
   {
      uintptr_t camera = 0;
      float game_eye[3] = {};
      float written_eye[3] = {};

      void Publish(uintptr_t cam, const float game[3], const float written[3])
      {
         camera = cam;
         std::memcpy(game_eye, game, 12);
         std::memcpy(written_eye, written, 12);
      }

      // False when the eye in the camera is not the one we wrote: another camera, or the game placed it itself since
      bool Restore(uintptr_t cam, const float current[3], float out[3]) const
      {
         if (cam == 0 || cam != camera || std::memcmp(current, written_eye, 12) != 0) return false;
         std::memcpy(out, game_eye, 12);
         return true;
      }
   };

   // Rotation the game itself gave the free-orbit camera since the previous frame (stick), apart from what following Hinako does
   struct OrbitStep
   {
      bool valid = false;
      float pivot[3] = {};
      float yaw = 0.f;   // Same direction as atan2(x, z) of target -> eye
      float pitch = 0.f; // Size only counts, the pose tells the direction
   };

   struct OrbitStepTracker
   {
      bool has_read = false;
      float read_yaw = 0.f;
      OrbitStep frame;
      bool has_pitch = false, has_start_pitch = false;
      float prev_pitch = 0.f, start_pitch = 0.f;

      // The game is about to derive its yaw from this eye and target
      void OnReadBack(const float eye[3], const float target[3])
      {
         const float dx = eye[0] - target[0], dz = eye[2] - target[2];
         has_read = std::isfinite(dx) && std::isfinite(dz) && dx * dx + dz * dz > 1.f;
         if (!has_read) return;
         read_yaw = std::atan2(dx, dz);
         std::memcpy(frame.pivot, target, 12);
      }

      // Pose time: yaw/pitch are the game's final angles. A repeat (PoseClock) adds to the same frame's rotation.
      OrbitStep Take(bool free_orbit, float yaw, float pitch, bool repeat)
      {
         if (!free_orbit || !std::isfinite(yaw) || !std::isfinite(pitch) || std::fabs(yaw) > 100.f)
         {
            *this = {};
            return {};
         }
         if (!repeat)
         {
            frame.valid = false;
            frame.yaw = 0.f;
            has_start_pitch = has_pitch;
            start_pitch = prev_pitch;
         }
         if (has_read)
         {
            frame.yaw += WrapPi(yaw - read_yaw);
            frame.valid = true;
         }
         frame.pitch = has_start_pitch ? pitch - start_pitch : 0.f;
         has_read = false;
         prev_pitch = pitch;
         has_pitch = true;
         return frame;
      }
   };

   struct FollowSmoothState
   {
      bool initialized = false;
      float prev_raw_eye[3] = {};
      float prev_raw_look[3] = {};
      float prev_target_look[3] = {}; // Includes the look-ahead
      float cur_eye[3] = {};
      float cur_look[3] = {};
      float vel_eye[3] = {};
      float vel_look[3] = {};
      float lead_vel[3] = {};
      float lead_weight = 0.f; // Fades the look-ahead in while the game's camera travels, out while it's parked

      void Reset()
      {
         initialized = false;
         lead_weight = 0.f;
         for (int i = 0; i < 3; i++)
         {
            vel_eye[i] = 0.f;
            vel_look[i] = 0.f;
            lead_vel[i] = 0.f;
         }
      }
   };

   struct FollowSmoothParams
   {
      bool enabled = true;
      float strength = 0.65f; // 0 = off, 1 = cinematic silky follow
      float dt = 1.f / 60.f;
      bool is_cutscene = false;
      OrbitStep orbit; // Passed straight through: only the camera's travel is smoothed, never the player's own rotation
   };

   // Turns p around pivot by yaw (as atan2(x, z)) and raises it by elev
   inline void RotateAround(float p[3], const float pivot[3], float yaw, float elev)
   {
      const float dx = p[0] - pivot[0], dy = p[1] - pivot[1], dz = p[2] - pivot[2];
      const float horiz = std::sqrt(dx * dx + dz * dz);
      if (horiz < 1e-3f) return;
      const float cy = std::cos(yaw), sy = std::sin(yaw), ce = std::cos(elev), se = std::sin(elev);
      const float k = (horiz * ce - dy * se) / horiz;
      p[0] = pivot[0] + (dx * cy + dz * sy) * k;
      p[1] = pivot[1] + dy * ce + horiz * se;
      p[2] = pivot[2] + (dz * cy - dx * sy) * k;
   }

   // Critically damped 2nd-order spring (true C1 ease-in from rest + zero-overshoot ease-out on stop).
   // Exact for a target moving evenly from target_from to target_to during the step, so the lag behind a running character
   // is the same whatever the frame time. Treating the target as already arrived makes it change with every long frame.
   inline void CriticallyDampedStep(float& cur, float& vel, float target_from, float target_to, float omega, float dt)
   {
      const float speed = (target_to - target_from) / dt;
      const float lag = 2.f * speed / omega; // Where the spring settles behind a target at this speed
      const float x = cur - target_from + lag;
      const float v = vel - speed;
      const float e = std::exp(-omega * dt);
      const float temp = (v + omega * x) * dt;
      vel = speed + (v - omega * temp) * e;
      cur = target_to - lag + (x + temp) * e;
   }

   inline void ApplyFollowSmoothing(FollowSmoothState& s, const FollowSmoothParams& p, float eye[3], float look[3])
   {
      if (!p.enabled || p.is_cutscene || p.strength <= 1e-3f)
      {
         s.Reset();
         return;
      }

      const float dt = std::isfinite(p.dt) ? std::clamp(p.dt, 0.f, 0.1f) : 0.f;
      const float strength = std::clamp(p.strength, 0.f, 1.f);

      if (!s.initialized)
      {
         std::memcpy(s.prev_raw_eye, eye, 12);
         std::memcpy(s.prev_raw_look, look, 12);
         std::memcpy(s.cur_eye, eye, 12);
         std::memcpy(s.prev_target_look, look, 12);
         std::memcpy(s.cur_look, look, 12);
         for (int i = 0; i < 3; i++) s.vel_eye[i] = s.vel_look[i] = s.lead_vel[i] = 0.f;
         s.lead_weight = 0.f;
         s.initialized = true;
         return;
      }

      const float rdx = eye[0] - s.prev_raw_eye[0];
      const float rdy = eye[1] - s.prev_raw_eye[1];
      const float rdz = eye[2] - s.prev_raw_eye[2];
      const float eye_travel2 = rdx * rdx + rdy * rdy + rdz * rdz;

      // Where the previous eye would be had the player already turned the camera then. What is left up to the new eye is travel.
      float from_eye[3] = { s.prev_raw_eye[0], s.prev_raw_eye[1], s.prev_raw_eye[2] };
      if (p.orbit.valid && dt >= 1e-5f)
      {
         const auto elevation = [](const float e[3], const float l[3]) { return std::atan2(e[1] - l[1], std::sqrt((e[0] - l[0]) * (e[0] - l[0]) + (e[2] - l[2]) * (e[2] - l[2]))); };
         const float max_elev = std::fabs(p.orbit.pitch);
         const float elev = std::clamp(elevation(eye, look) - elevation(s.prev_raw_eye, s.prev_raw_look), -max_elev, max_elev);
         RotateAround(from_eye, p.orbit.pivot, p.orbit.yaw, elev);
      }
      const float jx = eye[0] - from_eye[0], jy = eye[1] - from_eye[1], jz = eye[2] - from_eye[2];
      const float eye_jump2 = jx * jx + jy * jy + jz * jz;

      const float ldx = look[0] - s.prev_raw_look[0];
      const float ldy = look[1] - s.prev_raw_look[1];
      const float ldz = look[2] - s.prev_raw_look[2];
      const float look_jump2 = ldx * ldx + ldy * ldy + ldz * ldz;

      // Instant snap on camera cuts / room switches / teleports (> 120 cm eye jump or > 100 cm look jump)
      if (eye_jump2 > 120.f * 120.f || look_jump2 > 100.f * 100.f)
      {
         std::memcpy(s.prev_raw_eye, eye, 12);
         std::memcpy(s.prev_raw_look, look, 12);
         std::memcpy(s.cur_eye, eye, 12);
         std::memcpy(s.prev_target_look, look, 12);
         std::memcpy(s.cur_look, look, 12);
         for (int i = 0; i < 3; i++) s.vel_eye[i] = s.vel_look[i] = s.lead_vel[i] = 0.f;
         s.lead_weight = 0.f;
         return;
      }

      // No time passed (game paused): hold still. Any movement is made up for by the next real step.
      if (dt < 1e-5f)
      {
         std::memcpy(eye, s.cur_eye, 12);
         std::memcpy(look, s.cur_look, 12);
         return;
      }

      // Estimate horizontal target velocity for gentle look-ahead lead during running/sprinting
      const float inst_vx = ldx / dt;
      const float inst_vz = ldz / dt;
      const float lead_alpha = 1.f - std::exp(-6.f * dt);
      // Fixed-angle rooms (eye parked, below 3 cm/s, while the player walks around) get no look-ahead, so it adds no drift
      s.lead_weight += ((eye_travel2 >= 9.f * dt * dt ? 1.f : 0.f) - s.lead_weight) * lead_alpha;
      s.lead_vel[0] += (inst_vx - s.lead_vel[0]) * lead_alpha;
      s.lead_vel[2] += (inst_vz - s.lead_vel[2]) * lead_alpha;
      s.lead_vel[1] = 0.f;

      // Subtle look-ahead (up to 16 cm at sprint speed) in follow scenes; zero in fixed-cam rooms
      float target_look[3] = { look[0], look[1], look[2] };
      const float lv_len = std::sqrt(s.lead_vel[0] * s.lead_vel[0] + s.lead_vel[2] * s.lead_vel[2]);
      if (lv_len > 30.f)
      {
         const float lead_dist = std::clamp((lv_len - 30.f) * 0.028f * strength, 0.f, 16.f) * s.lead_weight;
         target_look[0] += (s.lead_vel[0] / lv_len) * lead_dist;
         target_look[2] += (s.lead_vel[2] / lv_len) * lead_dist;
      }

      // Critically damped spring frequencies: higher strength -> softer ease-in/ease-out, still tight & responsive
      // Tuned at 60 fps with a target that arrived half a frame early. The second factor keeps that lag (2/omega - 1/120 s).
      const auto tuned = [](float omega) { return omega / (1.f - omega / 240.f); };
      const float omega_eye = tuned(26.f - 14.f * strength);  // 26 rad/s (snappy) .. 12 rad/s (silky)
      const float omega_look = tuned(34.f - 14.f * strength); // 34 rad/s .. 20 rad/s (keeps Hinako crisply framed)

      for (int i = 0; i < 3; i++)
      {
         s.cur_eye[i] += from_eye[i] - s.prev_raw_eye[i];
         CriticallyDampedStep(s.cur_eye[i], s.vel_eye[i], from_eye[i], eye[i], omega_eye, dt);
         CriticallyDampedStep(s.cur_look[i], s.vel_look[i], s.prev_target_look[i], target_look[i], omega_look, dt);
      }

      // Hard safety leash so fast sprinting or tight corridor turns never let the camera lag too far behind
      const auto leash = [](float cur[3], const float tgt[3], float max_d)
      {
         const float dx = cur[0] - tgt[0], dy = cur[1] - tgt[1], dz = cur[2] - tgt[2];
         const float d2 = dx * dx + dy * dy + dz * dz;
         if (d2 > max_d * max_d)
         {
            const float inv = max_d / std::sqrt(d2);
            cur[0] = tgt[0] + dx * inv;
            cur[1] = tgt[1] + dy * inv;
            cur[2] = tgt[2] + dz * inv;
         }
      };
      leash(s.cur_eye, eye, 42.f);
      leash(s.cur_look, look, 22.f);

      std::memcpy(s.prev_raw_eye, eye, 12);
      std::memcpy(s.prev_raw_look, look, 12);
      std::memcpy(s.prev_target_look, target_look, 12);
      std::memcpy(eye, s.cur_eye, 12);
      std::memcpy(look, s.cur_look, 12);
   }

   struct OrbitState
   {
      bool has_prev_orbit = false;
      bool has_prev_look = false;      // Survives cutscenes (unlock off), so a scene change behind one is still seen as a cut
      float prev_eye_elev = 0.f;       // prev_* track the GAME camera (pre-smoothing), never our smoothed/offset pose
      float prev_eye_yaw = 0.f;
      float prev_eye[3] = {};
      float prev_look[3] = {};
      bool scene_is_free_orbit = false; // Latched once the game rotates horizontally itself: no yaw wiggle, no player pivot
      bool prev_native_free = false;
      float extra_elev_target = 0.f;   // Desired elevation offset past the game's pitch/terrain clamps
      float extra_elev_rad = 0.f;      // Exponentially smoothed elevation offset applied to camera
      float extra_yaw_target = 0.f;    // Bounded side-to-side yaw wiggle for fixed-angle scenes
      float extra_yaw_rad = 0.f;       // Exponentially smoothed yaw offset applied to camera
      float lower_stick_sign = -1.f;   // Auto-calibrated from live stick movement vs game pitch change
      float right_stick_sign = 1.f;    // Auto-calibrated from live stick movement vs game yaw change
      float elev_zero_pause = 0.f;     // Subtle tactile detent when returning from deep low angles
      float elev_blocked_time = 0.f;   // Seconds native pitch stayed stuck while stick was held in free-orbit
      uint32_t yaw_locked_frames = 0;  // Distinguishes truly fixed-yaw scenes from Common free-orbit stick deadzone
   };

   struct OrbitParams
   {
      bool unlock_low_angles = true;
      float zoom_scale = 1.f;
      float eye_height_offset = 0.f;
      float target_height_offset = 0.f;
      float pad_rx = 0.f;
      float pad_ry = 0.f;
      bool pad_r3 = false;
      float dt = 1.f / 60.f;
      // Optional live Hinako chest world position: in fixed-cam scenes where game lookAtPos is an arbitrary
      // room point (> 60 cm from Hinako), wiggle/orbit cleanly pivots around Hinako instead!
      bool has_player_pos = false;
      float player_pos[3] = {};
      // The game's own camera before follow smoothing. Smoothing adds look-ahead and lag, so deciding from the smoothed
      // pose mistakes the start of a native rotation for a locked camera. Falls back to eye/look when not provided.
      bool has_raw_game = false;
      float raw_game_eye[3] = {};
      float raw_game_look[3] = {};
      // The game's own free/fixed camera flag: 1 = right stick rotates natively, 0 = fixed/rail camera, -1 = unknown
      int native_free_orbit = -1;
      // Live in-game Camera X/Y Invert settings (0x000B1D20 / 0x000B1D30): 0 = Normal, 1 = Inverted, -1 = unknown (fallback auto-calibrate)
      int native_invert_x = -1;
      int native_invert_y = -1;
      // Live CameraCFieldMap native pitch [self+0xA8] and clamp bounds [self+0x6D4..0x6D0] when free-orbiting
      bool has_native_pitch_bounds = false;
      float native_pitch = 0.f;
      float native_min_pitch = 0.f;
      float native_max_pitch = 0.f;
   };

   struct GameCameraMotion
   {
      bool valid = false;      // Game eye/look form a usable orbit
      bool cut = false;        // Look target jumped > 120 cm (cut / teleport)
      bool rotating = false;   // The game itself is turning the camera horizontally
      bool eye_driven = false; // The eye swings around the target (not the target walking past a parked eye)
      float elev = 0.f, yaw = 0.f, d_elev = 0.f, d_yaw = 0.f;
   };

   // Measures what the game's own camera did since last frame and latches OrbitState::scene_is_free_orbit
   inline GameCameraMotion UpdateSceneClass(OrbitState& s, const OrbitParams& p, const float g_eye[3], const float g_look[3])
   {
      GameCameraMotion m;
      if (s.has_prev_orbit || s.has_prev_look)
      {
         const float lx = g_look[0] - s.prev_look[0], ly = g_look[1] - s.prev_look[1], lz = g_look[2] - s.prev_look[2];
         m.cut = lx * lx + ly * ly + lz * lz > 120.f * 120.f;
      }
      if (m.cut) s.scene_is_free_orbit = false;

      const float dx = g_eye[0] - g_look[0], dy = g_eye[1] - g_look[1], dz = g_eye[2] - g_look[2];
      const float horiz = std::sqrt(dx * dx + dz * dz);
      m.valid = horiz > 1e-3f && horiz * horiz + dy * dy > 100.f;
      if (m.valid)
      {
         m.elev = std::atan2(dy, horiz);
         m.yaw = std::atan2(dx, dz);
      }
      if (m.valid && s.has_prev_orbit && !m.cut)
      {
         m.d_elev = m.elev - s.prev_eye_elev;
         m.d_yaw = m.yaw - s.prev_eye_yaw;
         while (m.d_yaw > 3.14159265f) m.d_yaw -= 6.2831853f;
         while (m.d_yaw < -3.14159265f) m.d_yaw += 6.2831853f;

         // A parked fixed camera also changes yaw when Hinako walks past it. Only eye motion counts as rotation.
         const float ex = g_eye[0] - s.prev_eye[0], ez = g_eye[2] - s.prev_eye[2];
         const float arc = std::fabs(m.d_yaw) * horiz;
         const float eye_tan = (ex * std::cos(m.yaw) - ez * std::sin(m.yaw)) * (m.d_yaw < 0.f ? -1.f : 1.f);
         const float rot_eps = 0.004f * std::clamp(p.dt * 60.f, 0.25f, 1.f);
         m.eye_driven = arc > 0.f && eye_tan >= 0.5f * arc;
         // Running against the rotation nearly cancels the eye's own arc, so blocking the wiggle only needs a travelling eye.
         // Latching needs the eye to be what turns the view.
         const bool eye_travels = arc > 0.f && std::sqrt(ex * ex + ez * ez) >= 0.1f * arc;
         const bool fast = std::fabs(m.d_yaw) >= rot_eps && eye_travels;
         // The game eases in from a 0.2 deadzone, so light stick rotates far slower than rot_eps. Still not a locked camera.
         const bool slow = p.native_free_orbit != 0 && eye_travels && std::fabs(m.d_yaw) >= rot_eps * 0.1f;
         m.rotating = fast || slow;
         if (fast && m.eye_driven && std::fabs(p.pad_rx) > 0.15f) s.scene_is_free_orbit = true;
      }

      if (p.native_free_orbit >= 0)
      {
         const bool native_free = p.native_free_orbit > 0;
         if (native_free) s.scene_is_free_orbit = true;
         else if (s.prev_native_free) s.scene_is_free_orbit = false; // Walked into a rail/fixed camera zone without a cut
         s.prev_native_free = native_free;
      }
      return m;
   }

   inline void ApplyOrbitStep(OrbitState& s, const OrbitParams& p, float eye[3], float look[3])
   {
      if (p.unlock_low_angles)
      {
         const float g_eye[3] = { p.has_raw_game ? p.raw_game_eye[0] : eye[0], p.has_raw_game ? p.raw_game_eye[1] : eye[1], p.has_raw_game ? p.raw_game_eye[2] : eye[2] };
         const float g_look[3] = { p.has_raw_game ? p.raw_game_look[0] : look[0], p.has_raw_game ? p.raw_game_look[1] : look[1], p.has_raw_game ? p.raw_game_look[2] : look[2] };
         const GameCameraMotion game = UpdateSceneClass(s, p, g_eye, g_look);

         // Determine whether this is a fixed-cam scene whose lookAtPos is an arbitrary point away from Hinako
         // (never in free-orbit scenes, and judged by the game's true look target, not the smoothed one)
         bool use_player_pivot = false;
         float pivot[3] = { look[0], look[1], look[2] };
         if (p.has_player_pos && !s.scene_is_free_orbit &&
             std::isfinite(p.player_pos[0]) && std::isfinite(p.player_pos[1]) && std::isfinite(p.player_pos[2]))
         {
            const float plx = g_look[0] - p.player_pos[0];
            const float plz = g_look[2] - p.player_pos[2];
            const float horiz_to_player = std::sqrt(plx * plx + plz * plz);
            const float ex = eye[0] - p.player_pos[0];
            const float ey = eye[1] - p.player_pos[1];
            const float ez = eye[2] - p.player_pos[2];
            const float eye_to_player = std::sqrt(ex * ex + ey * ey + ez * ez);
            if (horiz_to_player > 60.f && eye_to_player > 25.f && eye_to_player < 3500.f)
            {
               use_player_pivot = true;
               pivot[0] = p.player_pos[0];
               pivot[1] = p.player_pos[1];
               pivot[2] = p.player_pos[2];
            }
         }

         const float dx = eye[0] - pivot[0], dy = eye[1] - pivot[1], dz = eye[2] - pivot[2];
         const float horiz = std::sqrt(dx * dx + dz * dz);
         const float dist = std::sqrt(horiz * horiz + dy * dy);
         if (dist > 10.f && horiz > 1e-3f && game.valid)
         {
            const float eye_elev = std::atan2(dy, horiz);
            const float eye_yaw = std::atan2(dx, dz);
            const float dt_clamped = std::clamp(p.dt, 0.001f, 0.1f);
            if (s.has_prev_orbit)
            {
               if (game.cut || p.pad_r3)
               {
                  s.extra_elev_target = 0.f;
                  s.extra_elev_rad = 0.f;
                  s.extra_yaw_target = 0.f;
                  s.extra_yaw_rad = 0.f;
                  s.elev_zero_pause = 0.f;
                  s.elev_blocked_time = 0.f;
                  s.yaw_locked_frames = 0u;
               }
               else
               {
                  const float d_elev = game.d_elev;
                  const float d_yaw = game.d_yaw;
                  const float elev_rate = std::fabs(d_elev) / dt_clamped;
                  const float yaw_rate = std::fabs(d_yaw) / dt_clamped;

                  // Prefer the game's live Camera X/Y Invert settings so polarity is exact from frame 0 on first Common entry
                  // and can never flip mid-stick or from terrain/collision camera pushes. Fall back to rate-based calibration
                  // only when those flags aren't available.
                  const bool calibrate = p.native_free_orbit != 0;
                  if (p.native_invert_y >= 0)
                     s.lower_stick_sign = (p.native_invert_y != 0) ? 1.f : -1.f;
                  else if (calibrate && std::fabs(p.pad_ry) > 0.30f && elev_rate > 0.15f && std::fabs(s.extra_elev_target) < 0.05f)
                     s.lower_stick_sign = (d_elev < 0.f) ? (p.pad_ry > 0.f ? 1.f : -1.f) : (p.pad_ry > 0.f ? -1.f : 1.f);

                  if (p.native_invert_x >= 0)
                     s.right_stick_sign = (p.native_invert_x != 0) ? -1.f : 1.f;
                  else if (calibrate && std::fabs(p.pad_rx) > 0.30f && game.eye_driven && yaw_rate > 0.18f && std::fabs(s.extra_yaw_target) < 0.05f)
                     s.right_stick_sign = (d_yaw > 0.f) ? (p.pad_rx > 0.f ? 1.f : -1.f) : (p.pad_rx > 0.f ? -1.f : 1.f);

                  // Tighter upward cap (+18 deg) avoids ceiling clipping indoors; deep ground-hugging low angle (-66 deg) with zoom-out + DXR floor clearance
                  const float min_extra = (std::min)(0.f, -1.15f - eye_elev);
                  const float max_extra = (std::min)(0.32f, (std::max)(0.f, 0.92f - eye_elev));
                  const float lower_in = p.pad_ry * s.lower_stick_sign;

                  // In free-orbit scenes (The Common), native SetPitch interpolates over 0.10 s with cosine ease-in, so per-frame
                  // d_elev starts small (and smaller still at 120-240 fps). Only unlock extra pitch when the native camera is actually
                  // at its pitch clamp [self+0x6D4..0x6D0] or blocked by terrain/hill collision past the ease-in ramp.
                  const bool free_orbit_pitch = (p.native_free_orbit == 1);
                  if (free_orbit_pitch && std::fabs(lower_in) > 0.35f && elev_rate < 0.06f)
                     s.elev_blocked_time = (std::min)(s.elev_blocked_time + dt_clamped, 1.f);
                  else
                     s.elev_blocked_time = 0.f;

                  const bool terrain_blocked = s.elev_blocked_time >= 0.15f;
                  const bool can_lower_unlock = free_orbit_pitch
                     ? ((p.has_native_pitch_bounds && p.native_pitch <= p.native_min_pitch + 0.025f) || terrain_blocked)
                     : (elev_rate < 0.48f);
                  const bool can_raise_unlock = free_orbit_pitch
                     ? ((p.has_native_pitch_bounds && p.native_pitch >= p.native_max_pitch - 0.025f) || terrain_blocked)
                     : (elev_rate < 0.48f);

                  if (std::fabs(lower_in) <= 0.12f)
                  {
                     s.elev_zero_pause = 0.f;
                  }
                  else if (lower_in > 0.12f)
                  {
                     // Lower camera / look upward
                     if (s.extra_elev_target > 0.f)
                     {
                        s.extra_elev_target = (std::max)(0.f, s.extra_elev_target - lower_in * 1.65f * dt_clamped);
                        if (s.extra_elev_target == 0.f) s.elev_zero_pause = 0.03f;
                     }
                     else if (s.elev_zero_pause > 0.f)
                     {
                        s.elev_zero_pause = (std::max)(0.f, s.elev_zero_pause - dt_clamped);
                     }
                     else if (can_lower_unlock)
                     {
                        s.extra_elev_target = std::clamp(s.extra_elev_target - lower_in * 1.55f * dt_clamped, min_extra, max_extra);
                     }
                  }
                  else // lower_in < -0.12f
                  {
                     // Raise camera / look downward (tightly capped so indoor rooms never clip into ceilings)
                     if (s.extra_elev_target < 0.f)
                     {
                        s.extra_elev_target = (std::min)(0.f, s.extra_elev_target - lower_in * 1.65f * dt_clamped);
                        if (s.extra_elev_target == 0.f) s.elev_zero_pause = 0.03f;
                     }
                     else if (s.elev_zero_pause > 0.f)
                     {
                        s.elev_zero_pause = (std::max)(0.f, s.elev_zero_pause - dt_clamped);
                     }
                     else if (can_raise_unlock)
                     {
                        s.extra_elev_target = std::clamp(s.extra_elev_target - lower_in * 1.15f * dt_clamped, min_extra, max_extra);
                     }
                  }

                  // Left/right wiggle (+/-16 deg) ONLY in truly fixed-yaw scenes!
                  // In free-orbit scenes (The Common) the game owns horizontal rotation: any leftover wiggle unwinds to 0.
                  // Otherwise require a confirmed fixed-cam pivot or a few consecutive frames of locked yaw at > 0.30
                  // deflection (longer when the game's own free/fixed flag is unavailable).
                  constexpr float kMaxYawWiggle = 0.28f; // +/-16 deg
                  const uint32_t lock_frames = p.native_free_orbit == 0 ? 3u : 6u;
                  const auto unwind_yaw = [&]()
                  {
                     const float step = 2.4f * dt_clamped;
                     s.extra_yaw_target = (s.extra_yaw_target > 0.f) ? (std::max)(0.f, s.extra_yaw_target - step) : (std::min)(0.f, s.extra_yaw_target + step);
                  };
                  if (s.scene_is_free_orbit)
                  {
                     s.yaw_locked_frames = 0u;
                     unwind_yaw();
                  }
                  else if (std::fabs(p.pad_rx) > 0.15f)
                  {
                     if (game.rotating)
                     {
                        s.yaw_locked_frames = 0u;
                        unwind_yaw();
                     }
                     else
                     {
                        if (std::fabs(p.pad_rx) > 0.30f || use_player_pivot || std::fabs(s.extra_yaw_target) > 1e-3f)
                           s.yaw_locked_frames = (std::min)(s.yaw_locked_frames + 1u, 10u);
                        if (use_player_pivot || s.yaw_locked_frames >= lock_frames)
                        {
                           s.extra_yaw_target = std::clamp(s.extra_yaw_target + (p.pad_rx * s.right_stick_sign) * 0.95f * dt_clamped, -kMaxYawWiggle, kMaxYawWiggle);
                        }
                     }
                  }
                  else
                  {
                     s.yaw_locked_frames = 0u;
                  }

                  s.extra_elev_target = std::clamp(s.extra_elev_target, min_extra, max_extra);
                  const float damp = 1.f - std::exp(-14.f * dt_clamped);
                  s.extra_elev_rad += (s.extra_elev_target - s.extra_elev_rad) * damp;
                  s.extra_yaw_rad += (s.extra_yaw_target - s.extra_yaw_rad) * damp;
                  if (std::fabs(s.extra_elev_rad) < 1e-4f && std::fabs(s.extra_elev_target) < 1e-4f) s.extra_elev_rad = 0.f;
                  if (std::fabs(s.extra_yaw_rad) < 1e-4f && std::fabs(s.extra_yaw_target) < 1e-4f) s.extra_yaw_rad = 0.f;
               }
            }
            s.prev_eye_elev = game.elev;
            s.prev_eye_yaw = game.yaw;
            std::memcpy(s.prev_eye, g_eye, 12);
            std::memcpy(s.prev_look, g_look, 12);
            s.has_prev_orbit = true;
            s.has_prev_look = true;

            if (std::fabs(s.extra_elev_rad) > 1e-4f || std::fabs(s.extra_yaw_rad) > 1e-4f)
            {
               const float orig_eye_y = eye[1];
               const float orig_look[3] = { look[0], look[1], look[2] };

               // In fixed-cam scenes pivoting around Hinako, orbit cleanly around Hinako and pull aim smoothly onto her!
               const float eye_yaw_off = use_player_pivot ? (s.extra_yaw_rad * 0.65f) : (s.extra_yaw_rad * 0.35f);
               const float aim_pan_yaw = use_player_pivot ? (s.extra_yaw_rad * 0.35f) : (s.extra_yaw_rad * 0.65f);
               const float new_yaw = eye_yaw + eye_yaw_off;

               const float new_elev = std::clamp(eye_elev + s.extra_elev_rad, -1.15f, 0.92f);
               const float se = std::sin(new_elev), ce = std::cos(new_elev);

               // Zoom slightly OUT on the low-angle axis (+22% pullback) while allowing genuine ground-hugging low angles
               const float low_t = std::clamp(-s.extra_elev_rad / 0.85f, 0.f, 1.f);
               const float low_zoom = 1.f + 0.22f * low_t;
               const float eff_dist = dist * low_zoom;

               float target_eye_y = pivot[1] + eff_dist * se;
               float target_horiz = eff_dist * ce;

               // Smoothly transition focus from arbitrary fixed-cam room point onto Hinako as wiggle engages
               float base_look[3] = { orig_look[0], orig_look[1], orig_look[2] };
               if (use_player_pivot)
               {
                  const float wiggle_mag = std::fabs(s.extra_yaw_rad) + std::fabs(s.extra_elev_rad);
                  const float u = std::clamp(wiggle_mag / 0.12f, 0.f, 1.f);
                  const float focus_t = u * u * (3.f - 2.f * u); // smoothstep onto Hinako
                  // Rotate original look offset with eye_yaw_off while blending focus smoothly onto Hinako
                  const float ox = orig_look[0] - pivot[0];
                  const float oy = orig_look[1] - pivot[1];
                  const float oz = orig_look[2] - pivot[2];
                  const float cy = std::cos(eye_yaw_off), sy = std::sin(eye_yaw_off);
                  const float rox = ox * cy + oz * sy;
                  const float roz = -ox * sy + oz * cy;
                  const float keep = 1.f - 0.85f * focus_t;
                  base_look[0] = pivot[0] + rox * keep;
                  base_look[1] = pivot[1] + oy * keep;
                  base_look[2] = pivot[2] + roz * keep;
               }
               look[0] = base_look[0];
               look[1] = base_look[1];
               look[2] = base_look[2];

               // Ground-hugging fallback floor guard (max 92 cm below pivot.y -> ~16-18 cm off floor) + progressive upward aim tilt (+48 cm)
               const float min_eye_y = pivot[1] - 92.f;
               if (target_eye_y < min_eye_y)
               {
                  target_eye_y = min_eye_y;
                  target_horiz = (std::max)(target_horiz, horiz * (0.96f + 0.16f * low_t));
                  look[1] = base_look[1] + 48.f * low_t;
               }
               else if (s.extra_elev_rad > 0.f)
               {
                  // Ceiling guard indoors: cap eye rise to +65 cm above game eye.y and convert excess into gentle downward aim tilt
                  const float max_eye_y = orig_eye_y + 65.f;
                  if (target_eye_y > max_eye_y)
                  {
                     const float excess_y = target_eye_y - max_eye_y;
                     target_eye_y = max_eye_y;
                     look[1] = base_look[1] - std::clamp(excess_y * 0.45f, 0.f, 45.f);
                  }
               }

               eye[0] = pivot[0] + std::sin(new_yaw) * target_horiz;
               eye[1] = target_eye_y;
               eye[2] = pivot[2] + std::cos(new_yaw) * target_horiz;

               // Apply smooth in-place horizontal aim pan around eye in the exact same viewing direction as eye_yaw_off
               if (std::fabs(aim_pan_yaw) > 1e-4f)
               {
                  const float fx = look[0] - eye[0];
                  const float fz = look[2] - eye[2];
                  const float cp = std::cos(aim_pan_yaw);
                  const float sp = std::sin(aim_pan_yaw);
                  look[0] = eye[0] + fx * cp + fz * sp;
                  look[2] = eye[2] - fx * sp + fz * cp;
               }
            }
         }
      }
      else
      {
         s.extra_elev_target = 0.f;
         s.extra_elev_rad = 0.f;
         s.extra_yaw_target = 0.f;
         s.extra_yaw_rad = 0.f;
         s.elev_zero_pause = 0.f;
         s.elev_blocked_time = 0.f;
         s.yaw_locked_frames = 0u;
         s.has_prev_orbit = false;
      }

      const bool has_zoom = std::fabs(p.zoom_scale - 1.f) > 1e-3f;
      const bool has_eye_y = std::fabs(p.eye_height_offset) > 1e-2f;
      const bool has_look_y = std::fabs(p.target_height_offset) > 1e-2f;
      if (has_zoom || has_eye_y || has_look_y)
      {
         look[1] += p.target_height_offset;
         if (has_zoom)
         {
            const float z = std::clamp(p.zoom_scale, 0.04f, 2.5f);
            eye[0] = look[0] + (eye[0] - look[0]) * z;
            eye[1] = look[1] + (eye[1] - look[1]) * z;
            eye[2] = look[2] + (eye[2] - look[2]) * z;
         }
         eye[1] += p.eye_height_offset;
      }
   }

   // Right-stick look-around in cutscenes. The stick position is the offset (no drift while held), and it glides back to the authored shot
   // on release. Everything is measured in the picture's own axes instead of world yaw/pitch, so it feels the same from every angle.
   struct CutsceneWiggleState
   {
      bool has_prev = false; // prev_* track the game's own camera, never our offset one
      float prev_eye[3] = {};
      float prev_look[3] = {};
      float prev_fwd[3] = {};
      float cur_yaw = 0.f;   // Radians the view is turned to the right of the picture
      float cur_pitch = 0.f; // Radians the view is turned to the top of the picture
      float vel_yaw = 0.f;
      float vel_pitch = 0.f;

      void Settle() { cur_yaw = cur_pitch = vel_yaw = vel_pitch = 0.f; }
   };

   struct CutsceneWiggleParams
   {
      static constexpr float kMaxYaw = 0.183f;    // 10.5 deg
      static constexpr float kMaxPitch = 0.131f;  // 7.5 deg
      static constexpr float kDeadzone = 0.14f;
      static constexpr float kCurve = 1.35f;
      static constexpr float kOmegaPush = 12.f;
      static constexpr float kOmegaReturn = 7.5f;
      static constexpr float kPivotDistance = 45.f;    // Pivot sits slightly ahead of the lens (tripod feel + subtle 3D depth parallax)
      static constexpr float kPivotMaxFraction = 0.35f; // Scales down in tight close-ups so the pivot stays well in front of the subject
      static constexpr float kCutDistance = 60.f; // Per pose, eye or look
      static constexpr float kCutCos = 0.88f;     // 28 deg

      bool active = false;
      float pad_rx = 0.f; // Raw stick, right and up positive
      float pad_ry = 0.f;
      bool pad_r3 = false;
      float dt = 1.f / 60.f;
   };

   inline float Dot3(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
   inline void Cross3(const float a[3], const float b[3], float out[3])
   {
      out[0] = a[1] * b[2] - a[2] * b[1];
      out[1] = a[2] * b[0] - a[0] * b[2];
      out[2] = a[0] * b[1] - a[1] * b[0];
   }

   // The picture's axes exactly as the game's D3DXMatrixLookAtRH derives them: right = fwd x up, top = right x fwd. Following the game's
   // up as close to the pole as it goes keeps "right" on the right of the picture. Only a view along up itself needs another axis.
   inline void CameraScreenBasis(const float fwd[3], const float up[3], float right[3], float top[3])
   {
      const float up_len = std::sqrt(Dot3(up, up));
      Cross3(fwd, up, right);
      float len = std::sqrt(Dot3(right, right));
      if (!(up_len > 1e-3f && std::isfinite(up_len) && len > 1e-3f * up_len))
      {
         const float level[3] = { 0.f, 1.f, 0.f }, depth[3] = { 0.f, 0.f, 1.f };
         Cross3(fwd, std::fabs(fwd[1]) < 0.98f ? level : depth, right);
         len = std::sqrt(Dot3(right, right));
      }
      for (int i = 0; i < 3; i++) right[i] /= len;
      Cross3(right, fwd, top);
   }

   // up: the game's up vector, or zero when unknown. Returns false when the shot is left exactly as it was.
   // Otherwise up is turned along with the view: with the old one the picture would also roll, by 15 deg in a shot from high above.
   inline bool ApplyCutsceneWiggle(CutsceneWiggleState& s, const CutsceneWiggleParams& p, float eye[3], float look[3], float up[3])
   {
      using P = CutsceneWiggleParams;
      float fwd[3] = { look[0] - eye[0], look[1] - eye[1], look[2] - eye[2] };
      const float dist = std::sqrt(Dot3(fwd, fwd));
      if (!p.active || !(dist >= 1.f) || !std::isfinite(dist))
      {
         s = {};
         return false;
      }
      for (float& f : fwd) f /= dist;

      const auto jumped = [](const float a[3], const float b[3])
      {
         const float d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
         return Dot3(d, d) > P::kCutDistance * P::kCutDistance;
      };
      const bool cut = s.has_prev && (jumped(eye, s.prev_eye) || jumped(look, s.prev_look) || Dot3(fwd, s.prev_fwd) < P::kCutCos);
      std::memcpy(s.prev_eye, eye, 12);
      std::memcpy(s.prev_look, look, 12);
      std::memcpy(s.prev_fwd, fwd, 12);
      s.has_prev = true;
      if (cut || p.pad_r3)
      {
         s.Settle();
         return false;
      }

      float target_yaw = 0.f, target_pitch = 0.f;
      const float mag = std::sqrt(p.pad_rx * p.pad_rx + p.pad_ry * p.pad_ry);
      const bool pushed = std::isfinite(mag) && mag > P::kDeadzone;
      if (pushed)
      {
         const float curved = std::pow((std::min)((mag - P::kDeadzone) / (1.f - P::kDeadzone), 1.f), P::kCurve);
         target_yaw = p.pad_rx / mag * curved * P::kMaxYaw;
         target_pitch = p.pad_ry / mag * curved * P::kMaxPitch;
      }

      const float dt = std::isfinite(p.dt) ? std::clamp(p.dt, 0.f, 0.1f) : 0.f;
      if (dt >= 1e-5f) // Holds still while the game is paused
      {
         const auto spring = [&](float& cur, float& vel, float target)
         {
            float omega = P::kOmegaPush;
            // Released while already on its way back: a softer spring couldn't stop in time and would swing past the authored shot
            if (!pushed) omega = cur * vel < 0.f ? std::clamp(-vel / cur, P::kOmegaReturn, P::kOmegaPush) : P::kOmegaReturn;
            CriticallyDampedStep(cur, vel, target, target, omega, dt);
         };
         spring(s.cur_yaw, s.vel_yaw, target_yaw);
         spring(s.cur_pitch, s.vel_pitch, target_pitch);
         // The last 1/20 of a 4K pixel
         if (!pushed && std::fabs(s.cur_yaw) + std::fabs(s.cur_pitch) < 2e-5f && std::fabs(s.vel_yaw) + std::fabs(s.vel_pitch) < 3e-4f) s.Settle();
      }
      const float angle = std::sqrt(s.cur_yaw * s.cur_yaw + s.cur_pitch * s.cur_pitch);
      if (angle < 1e-7f) return false;

      float right[3], top[3];
      CameraScreenBasis(fwd, up, right, top);
      float side[3]; // Where the view turns to
      for (int i = 0; i < 3; i++) side[i] = (right[i] * s.cur_yaw + top[i] * s.cur_pitch) / angle;

      // Rigid camera-centric rotation around a pivot slightly ahead of the lens (like a tripod head offset forward):
      // consistent feel at every shot distance while adding subtle foreground/background 3D depth parallax.
      const float pivot = (std::min)(P::kPivotDistance, dist * P::kPivotMaxFraction);
      const float turn_sin = std::sin(angle), turn_cos = std::cos(angle);
      const float half_sin = std::sin(angle * 0.5f), turn_versin = 2.f * half_sin * half_sin;
      if (!(Dot3(up, up) > 1e-6f)) std::memcpy(up, top, 12);
      const float up_fwd = Dot3(up, fwd), up_side = Dot3(up, side);
      for (int i = 0; i < 3; i++)
      {
         eye[i] += (fwd[i] * turn_versin - side[i] * turn_sin) * pivot;
         look[i] = eye[i] + (fwd[i] * turn_cos + side[i] * turn_sin) * dist;
         up[i] += fwd[i] * (up_fwd * (turn_cos - 1.f) - up_side * turn_sin) + side[i] * (up_fwd * turn_sin + up_side * (turn_cos - 1.f));
      }
      return true;
   }

   // World-space up vector of a free camera: level up tilted towards camera-right by roll (positive = clockwise tilt).
   // Same right-handed basis as the free cam movement: fwd = (sy*cp, sp, cy*cp), right = (-cy, 0, sy), up = right x fwd.
   inline void FreeCamUp(float yaw, float pitch, float roll, float out_up[3])
   {
      const float sy = std::sin(yaw), cy = std::cos(yaw);
      const float sp = std::sin(pitch), cp = std::cos(pitch);
      const float sr = std::sin(roll), cr = std::cos(roll);
      out_up[0] = cr * (-sy * sp) + sr * (-cy);
      out_up[1] = cr * cp;
      out_up[2] = cr * (-cy * sp) + sr * sy;
   }

   // Circular deadzone on the game's pad axes: x in -128..127, y stored as -1 - y. Without rescale the values outside of it stay
   // exactly as the pad reports them.
   inline void ApplyRadialDeadzone(int32_t& ax, int32_t& ay, float deadzone, bool rescale)
   {
      const float fx = std::clamp(float(ax) / 128.f, -1.f, 1.f);
      const float fy = std::clamp(float(-1 - ay) / 128.f, -1.f, 1.f);
      const float mag = std::sqrt(fx * fx + fy * fy);
      if (mag <= deadzone)
      {
         ax = 0;
         ay = 0;
         return;
      }
      if (!rescale) return;
      const float scaled = std::clamp((mag - deadzone) / (1.f - deadzone), 0.f, 1.f);
      const float ox = (fx / mag) * scaled;
      const float oy = (fy / mag) * scaled;
      ax = std::clamp(int32_t(std::lround(ox * 127.f)), -128, 127);
      ay = std::clamp(int32_t(std::lround(-1.f - oy * 127.f)), -128, 127);
   }

   // Free cam vertical FOV: degrees offset first, then optical zoom (magnification) on the image plane
   inline float FreeCamFov(float base_rad, float fov_deg, float zoom)
   {
      if (std::fabs(fov_deg) <= 0.01f && std::fabs(zoom - 1.f) <= 1e-3f) return base_rad;
      const float with_deg = std::clamp(base_rad + fov_deg * (3.14159265f / 180.f), 0.12f, 2.35f);
      const float eff = 2.f * std::atan(std::tan(with_deg * 0.5f) / std::clamp(zoom, 0.35f, 4.f));
      return std::clamp(eff, 0.12f, 2.35f);
   }
}
