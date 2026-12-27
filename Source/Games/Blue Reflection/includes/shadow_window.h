#pragma once
#include <algorithm>
#include <cmath>

// Where a shadow map is drawn inside a larger texture, so that its texels stay on the same spot of the world while the camera moves.
// The game fits every map to the view again in each frame: size and position of its texels change all the time, and the edges of shadows flicker with them.
// Drawing with a slightly smaller viewport keeps the size of the texels, moving it by less than a texel keeps their position. Whoever reads the map only needs the viewport to find every point again,
// so a wrong guess in here costs stability in that frame, never a wrong shadow.
// No Direct3D in here, "tests/shadow_motion_test.cpp" uses it too
namespace ShadowWindow
{
   // From the world to a shadow map: texture space is 0 to 1, offset is where the origin of the world lies
   struct Projection
   {
      double axis[3][3], scale[3], offset[3];
   };

   struct Viewport
   {
      double left = 0.5, top = 0.5, width = 0.0, height = 0.0;
   };

   // Row major, for row vectors
   struct Matrix
   {
      double m[4][4];
   };

   struct Map
   {
      Projection last;          // The game's, from the last frame that used the map
      bool has_last = false;
      double texel[2] = {};     // World units, kept for as long as possible
      Viewport viewport;
      bool locked = false;      // By a caster that stands in world coordinates. Nothing moves the viewport any more
      Matrix first, first_place; // The first caster of this frame, and where it stood in the last one
      bool has_first = false, has_first_place = false;
   };

   inline Matrix Multiply(const Matrix& a, const Matrix& b)
   {
      Matrix r = {};
      for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) for (int k = 0; k < 4; k++) r.m[i][j] += a.m[i][k] * b.m[k][j];
      return r;
   }

   // Only for matrices without perspective
   inline bool Invert(const Matrix& a, Matrix& r)
   {
      const auto& m = a.m;
      r = {};
      for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++)
         r.m[j][i] = m[(i + 1) % 3][(j + 1) % 3] * m[(i + 2) % 3][(j + 2) % 3] - m[(i + 1) % 3][(j + 2) % 3] * m[(i + 2) % 3][(j + 1) % 3];
      const double determinant = m[0][0] * r.m[0][0] + m[0][1] * r.m[1][0] + m[0][2] * r.m[2][0];
      if (determinant == 0.0 || !std::isfinite(determinant)) return false;
      for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) r.m[i][j] /= determinant;
      for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) r.m[3][j] -= m[3][i] * r.m[i][j];
      r.m[3][3] = 1.0;
      return true;
   }

   // Clip space turns into texture space. False if it isn't a parallel projection
   inline bool Read(const float* m, bool clip_space, Projection& p)
   {
      if (std::fabs(m[3]) + std::fabs(m[7]) + std::fabs(m[11]) > 1e-9 || std::fabs(m[15] - 1.f) > 1e-5) return false;
      for (int c = 0; c < 3; c++)
      {
         const double factor = !clip_space || c == 2 ? 1.0 : c == 0 ? 0.5 : -0.5, add = !clip_space || c == 2 ? 0.0 : 0.5;
         const double x = m[c] * factor, y = m[4 + c] * factor, z = m[8 + c] * factor;
         const double length = std::sqrt(x * x + y * y + z * z);
         if (!(length > 1e-12) || !std::isfinite(length) || !std::isfinite(m[12 + c])) return false;
         p.axis[c][0] = x / length; p.axis[c][1] = y / length; p.axis[c][2] = z / length;
         p.scale[c] = length;
         p.offset[c] = m[12 + c] * factor + add;
      }
      return true;
   }

   // Is this caster's matrix the plain one from the world to the map? Most of the scenery is stored in world coordinates
   inline bool IsWorld(const Projection& caster, const Projection& last)
   {
      for (int c = 0; c < 3; c++)
      {
         for (int i = 0; i < 3; i++) if (std::fabs(caster.axis[c][i] - last.axis[c][i]) > 1e-4) return false;
         if (std::fabs(caster.offset[c] / caster.scale[c] - last.offset[c] / last.scale[c]) > 0.25 / last.scale[c]) return false; // An object that was moved, or a cut
      }
      return true;
   }

   // Moves the viewport by up to half a texel, so that the origin of the world falls between two texels
   inline void Align(Map& map, const Projection& world)
   {
      const double x = map.viewport.left + world.offset[0] * map.viewport.width, y = map.viewport.top + world.offset[1] * map.viewport.height;
      map.viewport.left += std::round(x) - x;
      map.viewport.top += std::round(y) - y;
   }

   inline Matrix ToMatrix(const Projection& p)
   {
      Matrix r = {};
      for (int c = 0; c < 3; c++)
      {
         for (int i = 0; i < 3; i++) r.m[i][c] = p.axis[c][i] * p.scale[c];
         r.m[3][c] = p.offset[c];
      }
      r.m[3][3] = 1.0;
      return r;
   }

   inline bool ToProjection(const Matrix& m, Projection& p)
   {
      float values[16];
      for (int i = 0; i < 16; i++) values[i] = float(m.m[i / 4][i % 4]);
      return Read(values, false, p);
   }

   // For every caster until the map is locked. "caster" is null if its matrix isn't known. The size only gets decided by the first one
   inline void OnCaster(Map& map, const Projection* caster, bool first, double size)
   {
      if (first)
      {
         map.locked = false;
         map.viewport = { 0.5, 0.5, size - 1.0, size - 1.0 };
         if (caster)
         {
            double* const extent[2] = { &map.viewport.width, &map.viewport.height };
            for (int i = 0; i < 2; i++)
            {
               const double smallest = 1.0 / (caster->scale[i] * (size - 1.0)); // World units per texel if the map filled the texture
               if (!(map.texel[i] >= smallest && map.texel[i] <= smallest * 1.4)) map.texel[i] = smallest * 1.15;
               *extent[i] = 1.0 / (caster->scale[i] * map.texel[i]);
            }
         }
      }
      if (first)
      {
         map.has_first = caster != nullptr;
         if (caster) map.first = ToMatrix(*caster);
      }
      if (map.locked || !caster || !map.has_last) return;
      if (IsWorld(*caster, map.last))
      {
         Align(map, *caster);
         map.locked = true;
      }
      else if (first && map.has_first_place) // Often the figure of the player. If it stands still, it is as good as the scenery. If it doesn't, this is off by less than a texel
      {
         Matrix inverse;
         Projection world;
         if (Invert(map.first_place, inverse) && ToProjection(Multiply(inverse, map.first), world) && IsWorld(world, map.last)) Align(map, world);
      }
   }

   // Once the game's own matrix of this frame is known
   inline void OnUsed(Map& map, const Projection& world)
   {
      map.last = world;
      map.has_last = true;
      Matrix inverse;
      map.has_first_place = map.has_first && Invert(ToMatrix(world), inverse);
      if (map.has_first_place) map.first_place = Multiply(map.first, inverse);
   }

   // How far the origin of the world is off a texel, with the game's real matrix. In texels, up to 0.5
   inline double Error(const Map& map, const Projection& world)
   {
      const double x = map.viewport.left + world.offset[0] * map.viewport.width, y = map.viewport.top + world.offset[1] * map.viewport.height;
      return (std::max)(std::fabs(x - std::round(x)), std::fabs(y - std::round(y)));
   }

   // The camera: the eye, and the rays through the corners of the picture up to a depth of one unit
   struct View
   {
      double eye[3], ray[4][3];
   };

   // From two matrices of the shadow mask pass, see "mV2W" and "mP2W" in its shader
   inline bool ReadView(const float* view_to_world, const float* picture_to_world, View& view)
   {
      const auto Ray = [&](double x, double y, double* ray)
      {
         const double clip[4] = { x, y, 0.5, 1.0 };
         double p[4] = {};
         for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) p[j] += clip[i] * picture_to_world[i * 4 + j];
         for (int j = 0; j < 3; j++) ray[j] = p[j] / p[3] - view_to_world[12 + j];
      };
      double middle[3];
      Ray(0.0, 0.0, middle);
      const double length = std::sqrt(middle[0] * middle[0] + middle[1] * middle[1] + middle[2] * middle[2]);
      if (!(length > 1e-6) || !std::isfinite(length)) return false;
      for (int i = 0; i < 4; i++)
      {
         Ray(i & 1 ? 1.0 : -1.0, i & 2 ? 1.0 : -1.0, view.ray[i]);
         const double depth = (view.ray[i][0] * middle[0] + view.ray[i][1] * middle[1] + view.ray[i][2] * middle[2]) / length;
         if (!(depth > 1e-6) || !std::isfinite(depth)) return false;
         for (double& v : view.ray[i]) v /= depth;
      }
      for (int j = 0; j < 3; j++) view.eye[j] = view_to_world[12 + j];
      return true;
   }

   // How much larger the part of the first map that lies right in front of the camera is drawn once more. 1 if the map is fine enough as it is.
   // Only whole numbers: then the texels of both maps are steady together. Tight telephoto lenses (e.g. 16-deg cutscene close-ups) tighten the target texel size proportionally.
   inline int Zoom(const Map& map, int current_zoom = 0, const View* view = nullptr)
   {
      double wanted = 0.09; // World units per texel at standard ~45 deg FOV
      int max_zoom = 4;
      if (view)
      {
         const double dx = view->ray[2][0] - view->ray[0][0], dy = view->ray[2][1] - view->ray[0][1], dz = view->ray[2][2] - view->ray[0][2];
         const double tan_half_y = 0.5 * std::sqrt(dx * dx + dy * dy + dz * dz);
         if (tan_half_y > 0.02 && tan_half_y < 0.35)
         {
            const double fov_scale = std::clamp(tan_half_y / 0.41421356, 0.35, 1.0);
            wanted *= fov_scale;
            if (tan_half_y < 0.25) max_zoom = 6;
         }
      }
      const double texel = (std::max)(map.texel[0], map.texel[1]);
      if (!(texel > 0.0)) return 1;
      const double ratio = texel / wanted;
      const int raw = std::clamp(int(std::lround(ratio)), 1, max_zoom);
      if (current_zoom < 1 || current_zoom > max_zoom || raw == current_zoom) return raw;
      // +/-12% hysteresis deadband around the 1.5, 2.5, ... thresholds so slight camera pitch changes don't chatter near_zoom
      int z = current_zoom;
      while (z < max_zoom && ratio > (double(z) + 0.5) * 1.12) z++;
      while (z > 1 && ratio < (double(z) - 0.5) * 0.88) z--;
      return z;
   }

   // The viewport for that part. The whole map would be larger than the texture, only what the camera sees up close falls into it: as much depth as fits.
   // On telephoto cutscene shots where the subject (focus_dist) sits past 70% of the near-tile reach from the lens, centers the tile around focus_dist so close-up characters never fall out of the near tile.
   inline Viewport Enlarge(const Map& map, const View& view, int zoom, double size, double focus_dist = 0.0)
   {
      const Viewport& whole = map.viewport;
      const double extent[2] = { whole.width * zoom, whole.height * zoom };
      double eye[2], low[2], high[2], mid_along[2], depth = 1e9;
      double mid[3] = {};
      for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) mid[j] += 0.25 * view.ray[i][j];
      for (int c = 0; c < 2; c++)
      {
         const auto Along = [&](const double* v) { return (v[0] * map.last.axis[c][0] + v[1] * map.last.axis[c][1] + v[2] * map.last.axis[c][2]) * map.last.scale[c]; };
         eye[c] = Along(view.eye) + map.last.offset[c];
         mid_along[c] = Along(mid);
         low[c] = high[c] = 0.0;
         for (const auto& ray : view.ray) low[c] = (std::min)(low[c], Along(ray)), high[c] = (std::max)(high[c], Along(ray));
         depth = (std::min)(depth, 0.9 * size / (extent[c] * (high[c] - low[c])));
      }
      const bool center_on_focus = (focus_dist > 0.70 * depth && focus_dist < 2500.0);
      const double cx = center_on_focus ? (eye[0] + focus_dist * mid_along[0]) : (eye[0] + depth * (low[0] + high[0]) * 0.5);
      const double cy = center_on_focus ? (eye[1] + focus_dist * mid_along[1]) : (eye[1] + depth * (low[1] + high[1]) * 0.5);
      Viewport r;
      r.width = extent[0];
      r.height = extent[1];
      r.left = zoom * whole.left - std::floor(zoom * whole.left + cx * extent[0] - size * 0.5);
      r.top = zoom * whole.top - std::floor(zoom * whole.top + cy * extent[1] - size * 0.5);
      return r;
   }
}
