#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

namespace FrameGeneration
{
   enum class GenStatus : uint8_t { Generated, Skipped, Failed };

   // Row-major, row-vector (DirectXMath LH) camera matrices and world-space basis in meters
   // derived purely from Blue Reflection's unjittered world-to-clip matrix ("mW2P").
   struct CameraFrame
   {
      float view[16] = {};
      float proj[16] = {};
      float inv_proj[16] = {};
      float clip_to_prev[16] = {};
      float prev_to_clip[16] = {};
      float pos[3] = {};
      float right[3] = { 1.f, 0.f, 0.f };
      float up[3] = { 0.f, 1.f, 0.f };
      float fwd[3] = { 0.f, 0.f, 1.f };
      float near_m = 0.1f;
      float far_m = 1000.f;
      float fov = 0.8f;
      float aspect = 16.f / 9.f;
      bool valid = false;
   };

   namespace CameraMath
   {
      inline bool Invert4x4(const double (&m)[16], double (&out)[16])
      {
         double a[4][8] = {};
         for (int r = 0; r < 4; r++)
         {
            for (int c = 0; c < 4; c++) a[r][c] = m[r * 4 + c];
            a[r][4 + r] = 1.0;
         }
         for (int c = 0; c < 4; c++)
         {
            int pivot = c;
            for (int r = c + 1; r < 4; r++)
               if (std::abs(a[r][c]) > std::abs(a[pivot][c])) pivot = r;
            if (!(std::abs(a[pivot][c]) > 1e-300)) return false;
            std::swap(a[c], a[pivot]);
            const double inv = 1.0 / a[c][c];
            for (double& v : a[c]) v *= inv;
            for (int r = 0; r < 4; r++)
            {
               if (r == c) continue;
               const double f = a[r][c];
               for (int j = 0; j < 8; j++) a[r][j] -= f * a[c][j];
            }
         }
         for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) out[r * 4 + c] = a[r][4 + c];
         return true;
      }

      inline void Mul4x4(const double (&a)[16], const double (&b)[16], double (&out)[16])
      {
         for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++)
            {
               double s = 0.0;
               for (int k = 0; k < 4; k++) s += a[r * 4 + k] * b[k * 4 + c];
               out[r * 4 + c] = s;
            }
      }

      inline void SetIdentity(float (&m)[16])
      {
         std::memset(m, 0, sizeof(m));
         m[0] = m[5] = m[10] = m[15] = 1.f;
      }

      inline double Dot3(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

      inline bool Normalize3(double v[3])
      {
         const double l = std::sqrt(Dot3(v, v));
         if (!(l > 1e-12) || !std::isfinite(l)) return false;
         v[0] /= l; v[1] /= l; v[2] /= l;
         return true;
      }
   }

   inline CameraFrame DeriveCameraFrame(const double (&cur_w2p)[16], const double (&reproject)[16], bool has_prev, float near_cm, float far_cm, float fov, float aspect)
   {
      CameraFrame out = {};
      CameraMath::SetIdentity(out.view);
      CameraMath::SetIdentity(out.proj);
      CameraMath::SetIdentity(out.inv_proj);
      CameraMath::SetIdentity(out.clip_to_prev);
      CameraMath::SetIdentity(out.prev_to_clip);

      constexpr double cm_to_m = 0.01;
      out.near_m = (std::max)(near_cm * float(cm_to_m), 1e-4f);
      out.far_m = (std::max)(far_cm * float(cm_to_m), out.near_m + 1.f);
      out.fov = (fov > 0.05f && fov < 3.0f && std::isfinite(fov)) ? fov : 0.8f;
      out.aspect = (aspect > 0.1f && aspect < 10.f && std::isfinite(aspect)) ? aspect : (16.f / 9.f);

      // Default perspective projection in case decomposition fails
      const auto fill_fallback_proj = [&]()
      {
         const float ys = 1.f / std::tan(out.fov * 0.5f);
         const float xs = ys / out.aspect;
         const float q = out.far_m / (out.far_m - out.near_m);
         std::memset(out.proj, 0, sizeof(out.proj));
         out.proj[0] = xs;
         out.proj[5] = ys;
         out.proj[10] = q;
         out.proj[11] = 1.f;
         out.proj[14] = -out.near_m * q;
         double p_d[16], ip_d[16];
         for (int i = 0; i < 16; i++) p_d[i] = out.proj[i];
         if (CameraMath::Invert4x4(p_d, ip_d))
            for (int i = 0; i < 16; i++) out.inv_proj[i] = float(ip_d[i]);
      };

      const double len_w = std::sqrt(cur_w2p[3] * cur_w2p[3] + cur_w2p[7] * cur_w2p[7] + cur_w2p[11] * cur_w2p[11]);
      double inv_m[16];
      if (!(len_w > 1e-12) || !std::isfinite(len_w) || !CameraMath::Invert4x4(cur_w2p, inv_m) || !(std::abs(inv_m[11]) > 1e-18))
      {
         fill_fallback_proj();
         return out;
      }

      // World-space eye position: [E, 1] * M = [0, 0, offset, 0] => row 2 of inv(M) is [E, 1] / offset
      const double eye_cm[3] = { inv_m[8] / inv_m[11], inv_m[9] / inv_m[11], inv_m[10] / inv_m[11] };
      if (!std::isfinite(eye_cm[0]) || !std::isfinite(eye_cm[1]) || !std::isfinite(eye_cm[2]))
      {
         fill_fallback_proj();
         return out;
      }

      double F[3] = { cur_w2p[3] / len_w, cur_w2p[7] / len_w, cur_w2p[11] / len_w };
      double R[3] = { cur_w2p[0], cur_w2p[4], cur_w2p[8] };
      const double rf = CameraMath::Dot3(R, F);
      for (int i = 0; i < 3; i++) R[i] -= rf * F[i];
      if (!CameraMath::Normalize3(R))
      {
         fill_fallback_proj();
         return out;
      }
      double U[3] = { cur_w2p[1], cur_w2p[5], cur_w2p[9] };
      const double uf = CameraMath::Dot3(U, F), ur = CameraMath::Dot3(U, R);
      for (int i = 0; i < 3; i++) U[i] -= uf * F[i] + ur * R[i];
      if (!CameraMath::Normalize3(U))
      {
         fill_fallback_proj();
         return out;
      }

      // Normalize M so column 3 has unit direction (makes P[2][3] == +1)
      double m_norm[16];
      for (int i = 0; i < 16; i++) m_norm[i] = cur_w2p[i] / len_w;

      // Rigid orthonormal view matrix V_cm (columns are R, U, F) and its exact inverse invV_cm (rows are R, U, F, eye_cm)
      double V[16] = {};
      double invV[16] = {};
      for (int i = 0; i < 3; i++)
      {
         V[i * 4 + 0] = R[i];
         V[i * 4 + 1] = U[i];
         V[i * 4 + 2] = F[i];
         invV[0 * 4 + i] = R[i];
         invV[1 * 4 + i] = U[i];
         invV[2 * 4 + i] = F[i];
         invV[3 * 4 + i] = eye_cm[i];
      }
      V[12] = -CameraMath::Dot3(eye_cm, R) * cm_to_m;
      V[13] = -CameraMath::Dot3(eye_cm, U) * cm_to_m;
      V[14] = -CameraMath::Dot3(eye_cm, F) * cm_to_m;
      V[15] = 1.0;
      invV[15] = 1.0;

      // P_cm = invV_cm * m_norm, then convert translation row (row 3) from cm to meters so V_m * P_m yields identical homogeneous clip coords
      double P[16], invP[16];
      CameraMath::Mul4x4(invV, m_norm, P);
      for (int c = 0; c < 4; c++) P[12 + c] *= cm_to_m;
      if (!CameraMath::Invert4x4(P, invP))
      {
         fill_fallback_proj();
         return out;
      }

      for (int i = 0; i < 16; i++)
      {
         out.view[i] = float(V[i]);
         out.proj[i] = float(P[i]);
         out.inv_proj[i] = float(invP[i]);
      }
      for (int i = 0; i < 3; i++)
      {
         out.pos[i] = float(eye_cm[i] * cm_to_m);
         out.right[i] = float(R[i]);
         out.up[i] = float(U[i]);
         out.fwd[i] = float(F[i]);
      }
      if (has_prev)
      {
         double prev_to_cur[16];
         if (CameraMath::Invert4x4(reproject, prev_to_cur))
         {
            for (int i = 0; i < 16; i++)
            {
               out.clip_to_prev[i] = float(reproject[i]);
               out.prev_to_clip[i] = float(prev_to_cur[i]);
            }
         }
      }
      out.valid = true;
      return out;
   }
}
