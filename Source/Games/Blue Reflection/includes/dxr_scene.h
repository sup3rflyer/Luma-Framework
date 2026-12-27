#pragma once

#include "dxr_device.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

// Live DXR 1.1 Geometry Capture, Static BLAS Cache, Dynamic Skinned BLAS, and Per-Frame TLAS Builder.
//  - Static stage meshes: raw VB/IB bytes captured once at init_resource (zero GPU readbacks/stalls),
//    compiled once into FAST_TRACE static BLASes, and retained in a 360-degree room cache so off-screen walls/furniture
//    behind the camera stay in the TLAS for complete RT Reflections, RT Shadows, and RTGI.
//  - Skinned characters: unpacked on D3D12 from D3D11 Stream-Output clip-space vertices via Luma_BR_DXR_UnpackSkin
//    into a per-frame FAST_BUILD dynamic world-space BLAS.
namespace DXR
{
   struct InstanceMetaCPU
   {
      float albedo[3] = { 0.58f, 0.58f, 0.62f };
      float flags = 0.f;                     // >0.5 = skinned character
      uint32_t tri_attr_offset = UINT32_MAX; // UINT32_MAX = no static tri attrs
      uint32_t tex_index = 0;                // 0 = none (use albedo), 1..1023 = gBindlessTex[tex_index]
      uint32_t mat_flags = 0;                // bit 0: has_uv, bit 1: has_norm, bit 2: is_hair, bit 3: has_alpha_cutout
      uint32_t pad = 0;
   };
   static_assert(sizeof(InstanceMetaCPU) == 32, "InstanceMetaCPU must match HLSL DXRInstanceMeta (32 bytes)");

   struct TriAttrCPU
   {
      float uv0[2] = {};
      float uv1[2] = {};
      float uv2[2] = {};
      uint32_t n0 = 0x7FFF7FFFu; // Packed snorm16x2 octahedral object-space normal (0x7FFF7FFF = invalid)
      uint32_t n1 = 0x7FFF7FFFu;
      uint32_t n2 = 0x7FFF7FFFu;
   };
   static_assert(sizeof(TriAttrCPU) == 36, "TriAttrCPU must match HLSL DXRTriAttr (36 bytes)");

   struct SubmeshMetaCPU
   {
      uint32_t first_tri = 0;
      uint32_t end_tri = 0;
      uint32_t tri_attr_offset = UINT32_MAX;
      uint32_t tex_index = 0;
      float    albedo[3] = { 0.55f, 0.52f, 0.50f };
      uint32_t flags = 0; // bit 0 = is_hair, bit 1 = alpha is opacity (cutout), bit 2 = true character
   };
   static_assert(sizeof(SubmeshMetaCPU) == 32, "SubmeshMetaCPU must match HLSL DXRSubmeshMeta (32 bytes)");

   struct ConstantsCPU
   {
      float mV2W[16] = {};
      float mP2W[16] = {};
      float mW2P[16] = {};
      float mPrevW2P[16] = {};
      float litDir0[4] = {};
      float litCol0[4] = {};
      float litDir1[4] = {};
      float litCol1[4] = {};
      float ambCol[4] = {};
      float vEye[4] = {};
      float screenSize[4] = {};
      float jitterAndMisc[4] = {};
      float mPrevP2W[16] = {};
      float mPrevV2W[16] = {};
      float prevJitterMisc[4] = {}; // xy = previous frame full-res DLAA jitter px, zw = misc
   };

   struct LayoutInfo
   {
      UINT pos_slot = 0;
      UINT pos_offset = 0;
      DXGI_FORMAT pos_format = DXGI_FORMAT_UNKNOWN;
      UINT uv_slot = 0;
      UINT uv_offset = 0;
      DXGI_FORMAT uv_format = DXGI_FORMAT_UNKNOWN;
      UINT norm_slot = 0;
      UINT norm_offset = 0;
      DXGI_FORMAT norm_format = DXGI_FORMAT_UNKNOWN;
      bool valid = false;
      bool has_uv = false;
      bool has_norm = false;
   };

   struct CapturedBuffer
   {
      std::shared_ptr<std::vector<uint8_t>> bytes;
      bool is_vb = false;
      bool is_ib = false;
      std::atomic<uint64_t> lru_seq{ 0 };

      CapturedBuffer() = default;
      CapturedBuffer(std::shared_ptr<std::vector<uint8_t>> b, bool vb, bool ib, uint64_t seq)
         : bytes(std::move(b)), is_vb(vb), is_ib(ib), lru_seq(seq) {}
      CapturedBuffer(CapturedBuffer&& o) noexcept
         : bytes(std::move(o.bytes)), is_vb(o.is_vb), is_ib(o.is_ib), lru_seq(o.lru_seq.load(std::memory_order_relaxed)) {}
      CapturedBuffer& operator=(CapturedBuffer&& o) noexcept
      {
         bytes = std::move(o.bytes);
         is_vb = o.is_vb;
         is_ib = o.is_ib;
         lru_seq.store(o.lru_seq.load(std::memory_order_relaxed), std::memory_order_relaxed);
         return *this;
      }
   };

   struct CapturedTexture
   {
      DXGI_FORMAT res_fmt = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT srv_fmt = DXGI_FORMAT_UNKNOWN;
      uint32_t width = 0;
      uint32_t height = 0;
      std::vector<MipSlice> mips;
      size_t total_bytes = 0;
      std::atomic<uint64_t> lru_seq = 0;
      bool has_alpha_cutout = false;
   };

   struct BindlessEntry
   {
      uint32_t slot = 0;
      ComPtr<ID3D12Resource> tex;
      uint64_t last_used_frame = 0;
   };

   struct BlasKey
   {
      uintptr_t vb = 0;
      uintptr_t ib = 0;
      UINT start_index = 0;
      UINT index_count = 0;
      INT base_vertex = 0;
      UINT vb_offset = 0;
      UINT stride = 0;
      UINT pos_offset = 0;
      DXGI_FORMAT pos_format = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT ib_format = DXGI_FORMAT_UNKNOWN;
      uint8_t is_strip = 0;

      uintptr_t uv_vb = 0;
      UINT uv_vb_offset = 0;
      UINT uv_stride = 0;
      UINT uv_offset = 0;
      DXGI_FORMAT uv_format = DXGI_FORMAT_UNKNOWN;

      uintptr_t norm_vb = 0;
      UINT norm_vb_offset = 0;
      UINT norm_stride = 0;
      UINT norm_offset = 0;
      DXGI_FORMAT norm_format = DXGI_FORMAT_UNKNOWN;

      bool operator==(const BlasKey& o) const = default;
   };

   struct BlasKeyHash
   {
      size_t operator()(const BlasKey& k) const noexcept
      {
         uint64_t h = 14695981039346656037ull;
         auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
         mix(k.vb); mix(k.ib); mix((uint64_t(k.start_index) << 32) | k.index_count);
         mix((uint64_t(uint32_t(k.base_vertex)) << 32) | k.vb_offset);
         mix((uint64_t(k.stride) << 32) | k.pos_offset);
         mix((uint64_t(k.pos_format) << 32) | (uint64_t(k.ib_format) << 8) | k.is_strip);
         mix(k.uv_vb); mix((uint64_t(k.uv_vb_offset) << 32) | k.uv_stride);
         mix((uint64_t(k.uv_offset) << 32) | uint64_t(k.uv_format));
         mix(k.norm_vb); mix((uint64_t(k.norm_vb_offset) << 32) | k.norm_stride);
         mix((uint64_t(k.norm_offset) << 32) | uint64_t(k.norm_format));
         return size_t(h);
      }
   };

   struct StaticBlas
   {
      Buffer12 blas;
      uint32_t tri_count = 0;
      uint32_t tri_attr_offset = UINT32_MAX;
      uint32_t mat_flags = 0; // bit 0: has_uv, bit 1: has_norm
      float aabb_min[3] = { 0.f, 0.f, 0.f };
      float aabb_max[3] = { 0.f, 0.f, 0.f };
      bool has_aabb = false;
      uint64_t last_seen_frame = 0; // Scene::frame_counter of the last recorded draw (pruning never touches recently seen BLASes)
      uintptr_t vb = 0;
      uintptr_t ib = 0;
      uintptr_t uv_vb = 0;
      uintptr_t norm_vb = 0;
      bool failed = false;
   };

   struct RecordedInstance
   {
      BlasKey key;
      float transform[12] = {}; // 3x4 row-major world matrix (mL2W)
      InstanceMetaCPU meta;
      uintptr_t tex_handle = 0;
      uint64_t transform_hash = 0;
      uint8_t instance_mask = 0x03; // Bit 0 = shadow caster (0x01), Bit 1 = visible GBuffer (0x02)
      bool has_albedo = false;      // "meta.albedo" is of the bound texture and not the neutral default
   };

   // Decides which characters fit into the Stream-Output buffers when a crowd needs more than they have (one is ~84K body and ~51K hair vertices).
   // Draws are grouped by where they stand, so a character is kept or left out as a whole, body and hair, and the ones closest to the camera win
   // instead of the ones that the game happens to draw first. Uses the previous frame's demand. Record thread only.
   struct CrowdBudget
   {
      struct Group
      {
         float x = 0.f, z = 0.f, dist2 = 0.f;
         uint32_t skin = 0, hair = 0;
         bool kept = true;
      };
      static constexpr float kRadius = 160.f; // World units are cm. The first bones of one character's draws are up to 137 cm apart in the 1F Hallway, not counting the height
      static constexpr size_t kMaxGroups = 256;

      std::vector<Group> current, plan;
      uint32_t loose_skin = 0, loose_hair = 0; // Without a known position. They are always kept
      uint32_t left_out = 0;                   // Groups that the plan leaves out
      bool limited = false;

      static Group* Nearest(std::vector<Group>& groups, float x, float z, float radius)
      {
         Group* best = nullptr;
         float best_d2 = radius * radius;
         for (Group& g : groups)
         {
            const float dx = g.x - x, dz = g.z - z, d2 = dx * dx + dz * dz;
            if (d2 <= best_d2) { best_d2 = d2; best = &g; }
         }
         return best;
      }

      // Call for every draw that wants to be captured, also for the ones that are left out. "origin" can be null
      bool Admit(const float* origin, uint32_t verts, bool hair)
      {
         Group* g = origin ? Nearest(current, origin[0], origin[2], kRadius) : nullptr;
         if (!g && origin && current.size() < kMaxGroups)
         {
            g = &current.emplace_back();
            g->x = origin[0];
            g->z = origin[2];
         }
         if (g) (hair ? g->hair : g->skin) += verts;
         else (hair ? loose_hair : loose_skin) += verts;
         if (!limited || !origin) return true;
         const Group* const planned = Nearest(plan, origin[0], origin[2], kRadius * 1.5f); // They move a bit between frames
         return !planned || planned->kept;
      }

      // Call once per frame, after its last draw
      void EndFrame(const float eye[3], uint32_t max_skin, uint32_t max_hair)
      {
         uint64_t skin = loose_skin, hair = loose_hair;
         for (Group& g : current)
         {
            skin += g.skin;
            hair += g.hair;
            const Group* const before = limited ? Nearest(plan, g.x, g.z, kRadius * 1.5f) : nullptr;
            const float dx = g.x - eye[0], dz = g.z - eye[2];
            g.dist2 = (dx * dx + dz * dz) * ((before && !before->kept) ? 1.21f : 1.f); // 10% further, so that two at the same distance don't take turns
         }
         const float threshold = limited ? 0.95f : 1.f; // Not the same, so that it doesn't switch every frame
         limited = float(skin) > float(max_skin) * threshold || float(hair) > float(max_hair) * threshold;
         left_out = 0;
         if (limited)
         {
            std::sort(current.begin(), current.end(), [](const Group& a, const Group& b) { return a.dist2 < b.dist2; });
            const uint64_t skin_limit = uint64_t(max_skin) * 98 / 100, hair_limit = uint64_t(max_hair) * 98 / 100;
            skin = loose_skin;
            hair = loose_hair;
            bool skin_full = false, hair_full = false;
            for (Group& g : current)
            {
               skin_full |= skin + g.skin > skin_limit;
               hair_full |= g.hair != 0 && hair + g.hair > hair_limit;
               g.kept = !skin_full && (g.hair == 0 || !hair_full); // Trees that sway have no hair, so they don't have to go when only that is full
               if (g.kept)
               {
                  skin += g.skin;
                  hair += g.hair;
               }
               else left_out++;
            }
         }
         plan.swap(current);
         current.clear();
         loose_skin = loose_hair = 0;
      }
   };

   struct RecordedDynamicSubmesh
   {
      uint32_t first_tri = 0;
      uint32_t tri_count = 0;
      BlasKey uv_key;               // Static source VB/IB + TEXCOORD0 layout (UVs never deform during skinning!)
      uintptr_t tex_handle = 0;     // Bound PS t0 diffuse texture resource handle
      float albedo[3] = { 0.55f, 0.52f, 0.50f }; // Fallback linear average RGB from t0
      uint32_t flags = 0;           // bit 0 = is_hair, bit 1 = has_uv_key, bit 2 = true character, bit 3 = the pixel shader discards by the alpha of t0
   };

   struct DynUvEntry
   {
      uint32_t tri_attr_offset = UINT32_MAX;
      uint32_t tri_count = 0;
      uintptr_t uv_vb = 0;
      uintptr_t ib = 0;
      bool failed = false;
      uint64_t last_seen_frame = 0; // Scene::frame_counter of the last submesh that used these UVs
   };

   // Work done since the previous TakeHitchStats() call (feeds frame pacing diagnostics without a header dependency)
   struct HitchStats
   {
      uint32_t blas_built = 0;   // Static BLASes built
      uint32_t tex_built = 0;    // Bindless textures uploaded
      uint32_t uv_built = 0;     // Dynamic submesh UV slices extracted
      uint32_t readback_kb = 0;  // Staging payload drained in Present
      uint32_t releases = 0;     // Retired D3D12 resources released
      uint32_t exec_wait_us = 0; // Time blocked on DeviceState::exec_mutex (all threads)
      uint32_t cap_wait_us = 0;  // Time blocked on Scene::capture_mutex (all threads)
      uint32_t alloc_wait_us = 0; // Time blocked until the GPU was done with a command allocator
   };

   struct SceneDumpHeader
   {
      uint32_t magic = 0x31525844u; // "DXR1"
      uint32_t version = 1u;
      uint32_t mesh_count = 0;
      uint32_t instance_count = 0;
      uint32_t skin_vert_count = 0;
      uint32_t hair_vert_count = 0;
      uint32_t reserved[2] = {};
      ConstantsCPU constants = {};
   };

   struct SceneDumpInstance
   {
      uint32_t mesh_index = 0;
      uint8_t instance_mask = 0x03;
      uint8_t pad[3] = {};
      float transform[12] = {};
      float albedo[3] = { 0.58f, 0.58f, 0.62f };
      float flags = 0.f;
   };
   static_assert(sizeof(SceneDumpInstance) == 72, "SceneDumpInstance v1 binary layout compatibility");

   struct Scene
   {
      static constexpr size_t kMaxCapturedBytes = 512ull << 20;    // 512 MB VB/IB cap with LRU eviction across scene switches
      static constexpr size_t kMaxCapturedTexBytes = 384ull << 20; // 384 MB CPU mip chain cap (true LRU + cutout protection across long sessions!)
      // Once a cap is crossed, this much goes in one pass, so that a loading game doesn't have to search for the oldest again for every resource it creates
      static constexpr size_t kCapturedBytesAfterEviction = kMaxCapturedBytes / 10 * 9;
      static constexpr size_t kCapturedTexBytesAfterEviction = kMaxCapturedTexBytes / 10 * 9;
      // Streaming budget shared by ALL builds of one game frame (PreLight submeshes + BLASes + room textures + Refl submeshes).
      // Below the minimums a build is always allowed so streaming can never stall; above them CPU time, bytes and the caps all apply.
      static constexpr int64_t kBuildBudgetNs = 1500000;           // 1.5 ms CPU per frame
      static constexpr uint64_t kBuildBudgetBytes = 8ull << 20;    // 8 MB of uploads per frame
      static constexpr uint32_t kMinNewBlasPerFrame = 1;
      static constexpr uint32_t kMinNewTexPerFrame = 2;
      static constexpr uint32_t kMinNewDynUvPerFrame = 2;
      static constexpr uint32_t kMaxNewBlasPerFrame = 12;
      static constexpr uint32_t kMaxNewTexPerFrame = 16;
      static constexpr uint32_t kMaxNewDynUvPerFrame = 24;
      // Elevated streaming burst budget for ~30 frames after a scene/floor change so new rooms populate in 2-4 frames instead of 20+
      static constexpr int64_t kBurstBuildBudgetNs = 7000000;      // 7.0 ms CPU burst during room transition
      static constexpr uint64_t kBurstBuildBudgetBytes = 32ull << 20;
      static constexpr uint32_t kBurstMaxNewBlasPerFrame = 64;
      static constexpr uint32_t kBurstMaxNewTexPerFrame = 48;
      static constexpr uint32_t kBurstMaxNewDynUvPerFrame = 64;
      static constexpr uint32_t kMaxReleasesPerFrame = 8;          // Retired D3D12 resources destroyed per frame
      static constexpr size_t kReclaimHighWater = 2048;            // Backlog above which the faster rate below bounds held memory
      static constexpr uint32_t kMaxReleasesBacklogged = 32;
      static constexpr uint64_t kUploadRingBytes = 4ull << 20;     // Per frame slot; larger or overflowing uploads get their own buffer
      static constexpr uint32_t kTriAttrPruneUnseenFrames = 300;   // Only BLASes/UVs unseen for this long may be pruned for arena space
      static constexpr uint32_t kTriAttrReclaimCooldown = 120;     // Frames between arena reclaim attempts
      static constexpr uint32_t kMaxDynSubmeshes = 1024;           // Per-frame dynamic character submesh metadata table capacity (32 KB)
      static constexpr uint32_t kMaxTlasInstances = 4096;
      static constexpr uint32_t kMaxSkinVertices = 1048576;        // 4096 x 256 float4 texels (~349k skinned triangles — zero school crowd overflows!)
      static constexpr uint32_t kMaxHairVertices = 524288;         // 4096 x 128 float4 texels (~174k forward hair/sheer cloth/eye triangles)
      static constexpr uint32_t kInitTriAttrCapacity = 466000;     // ~16.8 MB unified static triangle UV+normal arena
      static constexpr uint32_t kMaxTriAttrCapacity = 4000000u;    // ~144 MB upper cap for unified triangle attribute arena
      static constexpr uint32_t kInvalidOctNormal = 0x7FFF7FFFu;

      // Global resource capture maps (populated from ReShade init_resource / init_pipeline on any thread)
      std::shared_mutex capture_mutex;
      std::unordered_map<uintptr_t, CapturedBuffer> captured_buffers;
      std::unordered_map<uintptr_t, LayoutInfo> captured_layouts;
      std::unordered_map<uintptr_t, std::array<float, 3>> captured_tex_albedo;
      std::unordered_set<uintptr_t> captured_tex_cutout;
      std::unordered_map<uintptr_t, std::shared_ptr<CapturedTexture>> captured_textures;
      size_t total_captured_bytes = 0;
      size_t total_captured_tex_bytes = 0;
      std::atomic<uint64_t> capture_lru_clock = 0;
      std::atomic<uint64_t> tex_lru_clock = 0;
      std::vector<uintptr_t> destroyed_buffers;
      std::vector<uintptr_t> destroyed_for_recorder;
      std::vector<uintptr_t> destroyed_for_gpu_cap;
      std::vector<uintptr_t> evicted_for_gpu_cap;
      std::atomic<bool> destroyed_overflow = false;
      // Whether the lists above have anything, so that nobody locks "capture_mutex" to find them empty. Only written with it
      std::atomic<bool> has_destroyed_buffers = false;
      std::atomic<bool> has_destroyed_for_recorder = false;
      std::atomic<bool> has_destroyed_for_gpu_cap = false;
      std::atomic<bool> has_evicted_for_gpu_cap = false;

      // One bit for all resources with the same hash: set as soon as anything here or in the recorder can hold on to the address of one of them. Never cleared.
      // The game destroys lots of resources that were never of any interest (constant buffers, staging copies...). Without the bit nobody has to hear about it
      static constexpr uint32_t kKnownHandleBits = 20; // 128 KB
      std::array<std::atomic<uint64_t>, (1ull << kKnownHandleBits) / 64> known_handles = {};
      static uint32_t KnownHandleBit(uintptr_t handle) { return uint32_t(((uint64_t(handle) >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - kKnownHandleBits)); }
      void MarkKnownHandle(uintptr_t handle)
      {
         const uint32_t bit = KnownHandleBit(handle);
         auto& word = known_handles[bit / 64];
         const uint64_t mask = 1ull << (bit % 64);
         if ((word.load(std::memory_order_relaxed) & mask) == 0) word.fetch_or(mask, std::memory_order_relaxed);
      }
      // The game can only destroy a resource once whoever created or used it is done with it: no more ordering needed
      bool MayKnowHandle(uintptr_t handle) const
      {
         const uint32_t bit = KnownHandleBit(handle);
         return (known_handles[bit / 64].load(std::memory_order_relaxed) >> (bit % 64)) & 1ull;
      }

      // D3D12 BLAS, TLAS, Bindless Textures & Static Attribute Arena state (owned by immediate/execution thread)
      std::unordered_map<BlasKey, StaticBlas, BlasKeyHash> blas_cache;
      std::unordered_map<BlasKey, DynUvEntry, BlasKeyHash> dyn_uv_cache;
      std::unordered_map<uintptr_t, BindlessEntry> gpu_textures;
      std::vector<uint32_t> free_bindless_slots;
      std::vector<uint32_t> pending_free_bindless_slots[kFramesInFlight];
      Device* bound_dev = nullptr;
      uint64_t frame_counter = 0;

      Buffer12 static_tri_attr;
      D3D12_RESOURCE_STATES static_tri_attr_state = D3D12_RESOURCE_STATE_COMMON;
      uint32_t static_tri_attr_count = 0;
      uint32_t static_tri_attr_capacity = 0;
      uint32_t live_tri_attrs = 0;
      bool tri_attr_arena_full = false;
      uint64_t tri_attr_next_reclaim = 0; // frame_counter before which the arena is not reclaimed again

      struct RetainedInstance
      {
         BlasKey key;
         float transform[12];
         InstanceMetaCPU meta;
         uintptr_t tex_handle = 0;
         bool has_albedo = false;
         uint64_t last_seen_frame = 0;
         uint32_t seen_count = 0;
         uint8_t instance_mask = 0x03;
      };
      // 360-degree room cache: keyed by (BlasKey, transform_hash) so identical hallway bays never overwrite each other off-screen
      std::unordered_map<uint64_t, RetainedInstance> room_cache;
      float last_cam_pos[3] = {};
      bool has_last_cam = false;

      // Per-frame deferred release list (keeps D3D12 upload/BLAS buffers alive for kFramesInFlight frames)
      std::vector<ComPtr<ID3D12Resource>> trash[kFramesInFlight];
      // Resources whose GPU fence HAS completed, waiting to be destroyed a few per frame (destroying a whole old room at once hitches)
      std::deque<ComPtr<ID3D12Resource>> reclaim_queue;
      uint32_t releases_this_frame = 0;

      // Persistently mapped staging memory per frame slot. Creating + releasing a separate upload buffer costs ~0.35-0.55 ms, more than
      // all other work of a typical BLAS or texture build. A slot is rewound only by CollectGarbage(), i.e. after its fence completed.
      Buffer12 upload_ring[kFramesInFlight];
      uint64_t upload_used[kFramesInFlight] = {};

      struct UploadSlice
      {
         ID3D12Resource* res = nullptr;
         uint64_t offset = 0;
         D3D12_GPU_VIRTUAL_ADDRESS gpu_va = 0;
         uint8_t* mapped = nullptr;
      };

      // Spending of the current frame's shared streaming budget (execution thread only)
      struct BuildBudget
      {
         uint32_t blas = 0;
         uint32_t tex = 0;
         uint32_t uv = 0;
         uint64_t bytes = 0;
         int64_t ns = 0;
      };
      enum class BuildKind : uint8_t { Blas, Tex, Uv };
      BuildBudget budget;
      uint64_t budget_frame = 0;
      uint32_t burst_frames_left = 0;
      // Set by BeginBuildFrame(). Offline callers (tests / replay) never call it: they get fresh item caps per call and no time or
      // byte limit, so how much of a scene they build never depends on machine speed.
      bool budget_per_frame = false;

      struct BuildTimer
      {
         int64_t& ns;
         const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
         explicit BuildTimer(int64_t& total) : ns(total) {}
         ~BuildTimer() { ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count(); }
      };

      // Reusable D3D12 buffers for TLAS & dynamic skinned/hair BLASes
      Buffer12 tlas;
      Buffer12 scratch;
      Buffer12 instance_descs[kFramesInFlight];
      // Read on every ray hit and cutout candidate, so shaders get DEFAULT-heap (VRAM) copies. The CPU only writes the paired staging buffers.
      Buffer12 instance_meta[kFramesInFlight];
      Buffer12 dyn_submeshes[kFramesInFlight];
      struct TableStaging
      {
         Buffer12 upload; // Persistently mapped UPLOAD buffer
         D3D12_RESOURCE_STATES gpu_state = D3D12_RESOURCE_STATE_COMMON; // State of the paired DEFAULT buffer within "batch"
         uint64_t batch = UINT64_MAX;

         void Reset()
         {
            upload.Reset();
            gpu_state = D3D12_RESOURCE_STATE_COMMON;
            batch = UINT64_MAX;
         }
      };
      TableStaging instance_meta_staging[kFramesInFlight];
      TableStaging dyn_submeshes_staging[kFramesInFlight];
      Buffer12 dummy_vert_vb; // 3 zero float3 verts so tSkinVerts/tHairVerts SRVs are always valid
      uint32_t skin_submesh_start = 0;
      uint32_t skin_submesh_count = 0;
      uint32_t hair_submesh_start = 0;
      uint32_t hair_submesh_count = 0;
      Buffer12 skin_vb;    // DEFAULT float3 world-space skinned vertices (kMaxSkinVertices * 12 bytes)
      Buffer12 skin_blas;
      Buffer12 hair_vb;    // DEFAULT float3 world-space forward hair/sheer cloth vertices (kMaxHairVertices * 12 bytes)
      Buffer12 hair_blas;
      D3D12_RESOURCE_STATES skin_vb_state = D3D12_RESOURCE_STATE_COMMON;
      D3D12_RESOURCE_STATES hair_vb_state = D3D12_RESOURCE_STATE_COMMON;
      bool has_skin_blas = false;
      bool has_hair_blas = false;
      bool has_tlas = false;
      bool skin_blas_ever_built = false;
      bool hair_blas_ever_built = false;
      uint32_t prev_skin_verts = 0;
      uint64_t prev_skin_topo_hash = 0;
      uint32_t skin_refit_age = 0;
      uint32_t prev_hair_verts = 0;
      uint64_t prev_hair_topo_hash = 0;
      uint32_t hair_refit_age = 0;
      uint32_t prev_tlas_count = 0;
      uint32_t tlas_refit_age = 0;
      bool tlas_topology_dirty = true;
      std::vector<D3D12_RAYTRACING_INSTANCE_DESC> cached_tlas_descs;
      std::vector<InstanceMetaCPU> cached_tlas_metas;
      int cached_skin_slot = -1;
      int cached_hair_slot = -1;
      uint32_t cached_static_count = 0;
      bool cached_tlas_valid = false;

      // Diagnostics
      std::atomic<uint32_t> stat_captured_buffers = 0;
      std::atomic<uint32_t> stat_captured_textures = 0;
      std::atomic<uint32_t> stat_bindless_tex = 0;
      std::atomic<uint32_t> stat_cutout_tex = 0;
      std::atomic<uint32_t> stat_cutout_inst = 0;
      std::atomic<uint32_t> stat_inst_no_handle = 0, stat_inst_no_tex = 0, stat_inst_no_albedo = 0; // Static instances without a t0 texture, whose texture isn't uploaded, and that use the default albedo
      std::atomic<uint32_t> stat_tri_attrs = 0;
      std::atomic<uint32_t> stat_empty_buffers = 0;
      std::atomic<uint32_t> stat_gpu_readbacks = 0;
      std::atomic<uint32_t> stat_tex_readbacks = 0;
      std::atomic<uint32_t> stat_missing_blas = 0;
      std::atomic<uint32_t> stat_static_blas = 0;
      std::atomic<uint32_t> stat_tlas_instances = 0;
      std::atomic<uint32_t> stat_skin_verts = 0;
      std::atomic<uint32_t> stat_hair_verts = 0;

      // Hitch telemetry, accumulated from any thread and drained once per Present by TakeHitchStats()
      std::atomic<uint32_t> hitch_blas_built = 0;
      std::atomic<uint32_t> hitch_tex_built = 0;
      std::atomic<uint32_t> hitch_uv_built = 0;
      std::atomic<uint32_t> hitch_readback_kb = 0;
      std::atomic<uint32_t> hitch_releases = 0;
      std::atomic<uint32_t> hitch_exec_wait_us = 0;
      std::atomic<uint32_t> hitch_cap_wait_us = 0;
      std::atomic<uint32_t> hitch_alloc_wait_us = 0;

      HitchStats TakeHitchStats()
      {
         HitchStats h;
         h.blas_built = hitch_blas_built.exchange(0, std::memory_order_relaxed);
         h.tex_built = hitch_tex_built.exchange(0, std::memory_order_relaxed);
         h.uv_built = hitch_uv_built.exchange(0, std::memory_order_relaxed);
         h.readback_kb = hitch_readback_kb.exchange(0, std::memory_order_relaxed);
         h.releases = hitch_releases.exchange(0, std::memory_order_relaxed);
         h.exec_wait_us = hitch_exec_wait_us.exchange(0, std::memory_order_relaxed);
         h.cap_wait_us = hitch_cap_wait_us.exchange(0, std::memory_order_relaxed);
         h.alloc_wait_us = hitch_alloc_wait_us.exchange(0, std::memory_order_relaxed);
         return h;
      }

      // Takes a lock and adds the time spent blocked to a telemetry counter (no clock reads when uncontended)
      template <class Lock, class Mutex>
      static Lock LockTimed(Mutex& mutex, std::atomic<uint32_t>& wait_us)
      {
         Lock lock(mutex, std::try_to_lock);
         if (!lock.owns_lock())
         {
            const auto start = std::chrono::steady_clock::now();
            lock.lock();
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
            wait_us.fetch_add(uint32_t(us), std::memory_order_relaxed);
         }
         return lock;
      }
      std::shared_lock<std::shared_mutex> LockCaptureShared() { return LockTimed<std::shared_lock<std::shared_mutex>>(capture_mutex, hitch_cap_wait_us); }
      std::unique_lock<std::shared_mutex> LockCaptureExclusive() { return LockTimed<std::unique_lock<std::shared_mutex>>(capture_mutex, hitch_cap_wait_us); }

      Scene()
      {
         InitBindlessSlots();
      }

      void InitBindlessSlots()
      {
         free_bindless_slots.clear();
         free_bindless_slots.reserve(kMaxBindlessTex - 1);
         for (uint32_t s = kMaxBindlessTex - 1; s >= 1; s--)
            free_bindless_slots.push_back(s);
      }

      // Opens the shared streaming budget. Call before CollectGarbage() in every batch: only the first batch of a frame resets it,
      // so PreLight and Reflections spend from the same 1.5 ms / 8 MB (or burst budget right after a scene/floor change).
      void BeginBuildFrame(uint64_t frame_index, bool scene_changed = false)
      {
         if (scene_changed) burst_frames_left = 30u;
         if (budget_per_frame && budget_frame == frame_index) return;
         if (budget_per_frame && !scene_changed && burst_frames_left > 0u) burst_frames_left--;
         budget_per_frame = true;
         budget_frame = frame_index;
         budget = {};
         releases_this_frame = 0;
      }

      bool CanBuild(BuildKind kind, uint64_t bytes = 0) const
      {
         const bool burst = burst_frames_left > 0u;
         uint32_t used = budget.blas, min_items = kMinNewBlasPerFrame, max_items = burst ? kBurstMaxNewBlasPerFrame : kMaxNewBlasPerFrame;
         if (kind == BuildKind::Tex) { used = budget.tex; min_items = kMinNewTexPerFrame; max_items = burst ? kBurstMaxNewTexPerFrame : kMaxNewTexPerFrame; }
         else if (kind == BuildKind::Uv) { used = budget.uv; min_items = kMinNewDynUvPerFrame; max_items = burst ? kBurstMaxNewDynUvPerFrame : kMaxNewDynUvPerFrame; }
         if (used >= max_items) return false;
         if (!budget_per_frame || used < min_items) return true;
         const int64_t max_ns = burst ? kBurstBuildBudgetNs : kBuildBudgetNs;
         const uint64_t max_bytes = burst ? kBurstBuildBudgetBytes : kBuildBudgetBytes;
         return budget.ns < max_ns && budget.bytes + bytes <= max_bytes;
      }

      // Must be called immediately after WaitForAllocator(slot), BEFORE any BLAS/TLAS builds in that slot!
      // That wait proves the GPU is done with everything in trash[slot]; only such resources ever enter reclaim_queue.
      void CollectGarbage(uint32_t slot)
      {
         const uint32_t fslot = slot % kFramesInFlight;
         for (auto& res : trash[fslot])
            if (res) reclaim_queue.push_back(std::move(res));
         trash[fslot].clear();
         upload_used[fslot] = 0;
         auto& pending = pending_free_bindless_slots[fslot];
         if (!pending.empty())
         {
            for (uint32_t s : pending)
            {
               if (bound_dev)
                  bound_dev->WriteBindlessSRV(s, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
               free_bindless_slots.push_back(s);
            }
            pending.clear();
         }

         if (!budget_per_frame) releases_this_frame = 0;
         const uint32_t max_releases = reclaim_queue.size() > kReclaimHighWater ? kMaxReleasesBacklogged : kMaxReleasesPerFrame;
         uint32_t released = 0;
         while (!reclaim_queue.empty() && releases_this_frame < max_releases)
         {
            reclaim_queue.pop_front();
            releases_this_frame++;
            released++;
         }
         if (released > 0) hitch_releases.fetch_add(released, std::memory_order_relaxed);
      }

      void DrainDestroyedForRecorder(std::vector<uintptr_t>& out)
      {
         if (!has_destroyed_for_recorder.load(std::memory_order_acquire)) return;
         const auto lock = LockCaptureExclusive();
         has_destroyed_for_recorder.store(false, std::memory_order_relaxed);
         out.swap(destroyed_for_recorder);
      }

      void DrainDestroyedForGpuCap(std::vector<uintptr_t>& out)
      {
         if (!has_destroyed_for_gpu_cap.load(std::memory_order_acquire)) return;
         const auto lock = LockCaptureExclusive();
         has_destroyed_for_gpu_cap.store(false, std::memory_order_relaxed);
         out.swap(destroyed_for_gpu_cap);
      }

      void DrainEvictedForGpuCap(std::vector<uintptr_t>& out)
      {
         if (!has_evicted_for_gpu_cap.load(std::memory_order_acquire)) return;
         const auto lock = LockCaptureExclusive();
         has_evicted_for_gpu_cap.store(false, std::memory_order_relaxed);
         out.swap(evicted_for_gpu_cap);
      }

      static bool IsBlockCompressedFormat(DXGI_FORMAT fmt)
      {
         return fmt == DXGI_FORMAT_BC1_TYPELESS || fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB ||
                fmt == DXGI_FORMAT_BC2_TYPELESS || fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC2_UNORM_SRGB ||
                fmt == DXGI_FORMAT_BC3_TYPELESS || fmt == DXGI_FORMAT_BC3_UNORM || fmt == DXGI_FORMAT_BC3_UNORM_SRGB ||
                fmt == DXGI_FORMAT_BC7_TYPELESS || fmt == DXGI_FORMAT_BC7_UNORM || fmt == DXGI_FORMAT_BC7_UNORM_SRGB;
      }

      static bool IsSupportedDiffuseFormat(DXGI_FORMAT fmt)
      {
         return IsBlockCompressedFormat(fmt) ||
                fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS || fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                fmt == DXGI_FORMAT_B8G8R8X8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
      }

      void InvalidateAccelerationStructures()
      {
         has_skin_blas = false;
         has_hair_blas = false;
         has_tlas = false;
         skin_blas_ever_built = false;
         hair_blas_ever_built = false;
         prev_skin_verts = 0;
         prev_hair_verts = 0;
         prev_skin_topo_hash = 0;
         prev_hair_topo_hash = 0;
         skin_refit_age = 0;
         hair_refit_age = 0;
         prev_tlas_count = 0;
         tlas_refit_age = 0;
         tlas_topology_dirty = true;
         cached_tlas_valid = false;
         cached_skin_slot = -1;
         cached_hair_slot = -1;
      }

      bool HasBuffer(uintptr_t handle)
      {
         if (!handle) return false;
         MarkKnownHandle(handle); // Whoever asks may keep it
         const auto lock = LockCaptureShared();
         auto it = captured_buffers.find(handle);
         if (it == captured_buffers.end()) return false;
         it->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
         return true;
      }

      bool HasTexture(uintptr_t handle)
      {
         if (!handle) return false;
         MarkKnownHandle(handle);
         const auto lock = LockCaptureShared();
         return captured_textures.find(handle) != captured_textures.end();
      }

      void Reset(Device* dev = nullptr)
      {
         Device* target_dev = dev ? dev : bound_dev;
         if (target_dev && target_dev->ready && target_dev->dev12 && target_dev->srv_heap)
         {
            for (const auto& [h, e] : gpu_textures)
               target_dev->WriteBindlessSRV(e.slot, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            for (const auto& v : pending_free_bindless_slots)
               for (uint32_t s : v)
                  target_dev->WriteBindlessSRV(s, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
         }
         gpu_textures.clear();
         for (auto& v : pending_free_bindless_slots) v.clear();
         InitBindlessSlots();
         bound_dev = nullptr;
         frame_counter = 0;
         static_tri_attr.Reset();
         static_tri_attr_state = D3D12_RESOURCE_STATE_COMMON;
         static_tri_attr_count = 0;
         static_tri_attr_capacity = 0;
         live_tri_attrs = 0;
         tri_attr_arena_full = false;
         tri_attr_next_reclaim = 0;
         budget = {};
         budget_per_frame = false;
         releases_this_frame = 0;
         destroyed_overflow.store(false, std::memory_order_relaxed);
         stat_bindless_tex = 0;
         stat_tri_attrs = 0;

         for (auto& v : trash) v.clear();
         for (auto& b : upload_ring) b.Reset();
         for (uint64_t& used : upload_used) used = 0;
         reclaim_queue.clear(); // Teardown / device reset: callers flushed the GPU, so release everything now
         blas_cache.clear();
         dyn_uv_cache.clear();
         room_cache.clear();
         cached_tlas_descs.clear();
         cached_tlas_metas.clear();
         tlas.Reset();
         scratch.Reset();
         for (auto& b : instance_descs) b.Reset();
         for (auto& b : instance_meta) b.Reset();
         for (auto& b : dyn_submeshes) b.Reset();
         for (auto& b : instance_meta_staging) b.Reset();
         for (auto& b : dyn_submeshes_staging) b.Reset();
         dummy_vert_vb.Reset();
         skin_submesh_start = 0;
         skin_submesh_count = 0;
         hair_submesh_start = 0;
         hair_submesh_count = 0;
         skin_vb.Reset();
         skin_blas.Reset();
         hair_vb.Reset();
         hair_blas.Reset();
         skin_vb_state = D3D12_RESOURCE_STATE_COMMON;
         hair_vb_state = D3D12_RESOURCE_STATE_COMMON;
         has_last_cam = false;
         InvalidateAccelerationStructures();
      }

      void OnBufferCreated(uintptr_t handle, const void* initial_data, size_t byte_width, bool is_vb, bool is_ib)
      {
         if (!handle || byte_width == 0 || byte_width > (32ull << 20)) return;
         if (!is_vb && !is_ib) return;
         if (!initial_data) { stat_empty_buffers++; return; }
         MarkKnownHandle(handle);
         // Copy the payload before locking, and free replaced/evicted payloads after unlocking (declared before the lock):
         // the record thread takes capture_mutex on every draw, so nothing multi-MB may happen while it is held.
         const auto* src = static_cast<const uint8_t*>(initial_data);
         auto bytes = std::make_shared<std::vector<uint8_t>>(src, src + byte_width);
         std::vector<std::shared_ptr<std::vector<uint8_t>>> retired;
         const auto lock = LockCaptureExclusive();
         auto prev_it = captured_buffers.find(handle);
         const size_t prev_sz = (prev_it != captured_buffers.end() && prev_it->second.bytes) ? prev_it->second.bytes->size() : 0;
         size_t projected = total_captured_bytes - (std::min)(total_captured_bytes, prev_sz) + byte_width;
         // LRU-evict oldest buffers when crossing cap so scene switches NEVER stop capturing new rooms!
         if (projected > kMaxCapturedBytes)
         {
            using Item = decltype(captured_buffers)::iterator;
            std::vector<std::pair<uint64_t, Item>> by_age;
            by_age.reserve(captured_buffers.size());
            for (auto it = captured_buffers.begin(); it != captured_buffers.end(); ++it)
               if (it->first != handle) by_age.emplace_back(it->second.lru_seq.load(std::memory_order_relaxed), it);
            std::sort(by_age.begin(), by_age.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& [age, oldest] : by_age)
            {
               if (projected <= kCapturedBytesAfterEviction) break;
               const size_t esz = oldest->second.bytes ? oldest->second.bytes->size() : 0;
               total_captured_bytes -= (std::min)(total_captured_bytes, esz);
               projected -= (std::min)(projected, esz);
               if (evicted_for_gpu_cap.size() < 65536) evicted_for_gpu_cap.push_back(oldest->first);
               retired.push_back(std::move(oldest->second.bytes));
               captured_buffers.erase(oldest); // The other iterators stay valid
            }
            has_evicted_for_gpu_cap.store(!evicted_for_gpu_cap.empty(), std::memory_order_release);
         }
         if (projected > kMaxCapturedBytes) return;
         if (prev_it != captured_buffers.end()) retired.push_back(std::move(prev_it->second.bytes));
         total_captured_bytes = total_captured_bytes - (std::min)(total_captured_bytes, prev_sz) + byte_width;
         const uint64_t seq = capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1;
         captured_buffers.insert_or_assign(handle, CapturedBuffer{ std::move(bytes), is_vb, is_ib, seq });
         stat_captured_buffers = uint32_t(captured_buffers.size());
      }

      // Fast BC7 block decoder (official D3D11 BC7 spec, modes 0..7):
      // Counts transparent (<90/255) and opaque (>=166/255) texels for alpha-cutout detection
      // and extracts average sRGB [0..1] color + alpha weight for fallback albedo estimation.
      static void DecodeBC7BlockSummary(const uint8_t blk[16], uint32_t& out_low_a, uint32_t& out_high_a, uint32_t& out_total, float out_srgb_sum[3], float& out_wsum)
      {
         out_low_a = out_high_a = out_total = 0u;
         out_srgb_sum[0] = out_srgb_sum[1] = out_srgb_sum[2] = 0.f;
         out_wsum = 0.f;

         uint64_t lo = 0, hi = 0;
         std::memcpy(&lo, blk + 0, 8);
         std::memcpy(&hi, blk + 8, 8);
         const uint32_t mbyte = uint32_t(lo & 0xFFu);
         if (mbyte == 0u) return; // Reserved invalid BC7 mode
         int mode = 0;
         while (((mbyte >> mode) & 1u) == 0u) mode++;
         int bp = mode + 1;

         auto rb = [&](int n) -> uint32_t
         {
            uint32_t v = 0u;
            if (bp < 64)
            {
               const int take = (std::min)(n, 64 - bp);
               v = uint32_t((lo >> bp) & ((1ull << take) - 1ull));
               if (take < n)
                  v |= uint32_t((hi & ((1ull << (n - take)) - 1ull)) << take);
            }
            else
            {
               v = uint32_t((hi >> (bp - 64)) & ((1ull << n) - 1ull));
            }
            bp += n;
            return v;
         };
         auto exp8 = [](uint32_t v, int bits) -> uint32_t
         {
            return (v << (8 - bits)) | (v >> (2 * bits - 8));
         };
         static constexpr uint32_t kW2[4]  = { 0, 21, 43, 64 };
         static constexpr uint32_t kW3[8]  = { 0, 9, 18, 27, 37, 46, 55, 64 };
         static constexpr uint32_t kW4[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };
         auto interp = [](uint32_t e0, uint32_t e1, uint32_t w) -> uint32_t
         {
            return ((64u - w) * e0 + w * e1 + 32u) >> 6;
         };

         if (mode <= 3)
         {
            // Modes 0..3 have NO alpha channel: all 16 texels are opaque (255)
            static constexpr int kNs[4] = { 3, 2, 3, 2 };
            static constexpr int kPb[4] = { 4, 6, 6, 6 };
            static constexpr int kCb[4] = { 4, 6, 5, 7 };
            const int ne = kNs[mode] * 2;
            const int cb = kCb[mode];
            bp += kPb[mode];
            uint32_t r[6] = {}, g[6] = {}, b[6] = {};
            for (int i = 0; i < ne; i++) r[i] = rb(cb);
            for (int i = 0; i < ne; i++) g[i] = rb(cb);
            for (int i = 0; i < ne; i++) b[i] = rb(cb);
            uint32_t rs = 0, gs = 0, bs = 0;
            if (mode == 0 || mode == 3)
            {
               for (int i = 0; i < ne; i++)
               {
                  const uint32_t p = rb(1);
                  rs += exp8((r[i] << 1) | p, cb + 1);
                  gs += exp8((g[i] << 1) | p, cb + 1);
                  bs += exp8((b[i] << 1) | p, cb + 1);
               }
            }
            else if (mode == 1)
            {
               uint32_t sp[2] = { rb(1), rb(1) };
               for (int i = 0; i < ne; i++)
               {
                  const uint32_t p = sp[i >> 1];
                  rs += exp8((r[i] << 1) | p, cb + 1);
                  gs += exp8((g[i] << 1) | p, cb + 1);
                  bs += exp8((b[i] << 1) | p, cb + 1);
               }
            }
            else
            {
               for (int i = 0; i < ne; i++)
               {
                  rs += exp8(r[i], cb);
                  gs += exp8(g[i], cb);
                  bs += exp8(b[i], cb);
               }
            }
            out_high_a = 16u;
            out_total = 16u;
            const float inv = 1.f / (255.f * float(ne));
            out_srgb_sum[0] = float(rs) * inv;
            out_srgb_sum[1] = float(gs) * inv;
            out_srgb_sum[2] = float(bs) * inv;
            out_wsum = 1.f;
            return;
         }

         if (mode == 4 || mode == 5)
         {
            const uint32_t rot = rb(2);
            const uint32_t isel = (mode == 4) ? rb(1) : 0u;
            const int cb = (mode == 4) ? 5 : 7;
            const int ab = (mode == 4) ? 6 : 8;
            uint32_t r[2] = { exp8(rb(cb), cb), exp8(rb(cb), cb) };
            uint32_t g[2] = { exp8(rb(cb), cb), exp8(rb(cb), cb) };
            uint32_t b[2] = { exp8(rb(cb), cb), exp8(rb(cb), cb) };
            uint32_t a[2] = { exp8(rb(ab), ab), exp8(rb(ab), ab) };
            uint32_t idxA[16] = {}, idxB[16] = {};
            idxA[0] = rb(1);
            for (int p = 1; p < 16; p++) idxA[p] = rb(2);
            if (mode == 4)
            {
               idxB[0] = rb(2);
               for (int p = 1; p < 16; p++) idxB[p] = rb(3);
            }
            else
            {
               idxB[0] = rb(1);
               for (int p = 1; p < 16; p++) idxB[p] = rb(2);
            }
            const bool c3 = (mode == 4 && isel != 0u);
            const bool a3 = (mode == 4 && isel == 0u);
            const uint32_t* cidx = c3 ? idxB : idxA;
            const uint32_t* aidx = c3 ? idxA : idxB;
            for (int p = 0; p < 16; p++)
            {
               const uint32_t cw = c3 ? kW3[cidx[p]] : kW2[cidx[p]];
               const uint32_t aw = a3 ? kW3[aidx[p]] : kW2[aidx[p]];
               uint32_t rv = interp(r[0], r[1], cw);
               uint32_t gv = interp(g[0], g[1], cw);
               uint32_t bv = interp(b[0], b[1], cw);
               uint32_t av = interp(a[0], a[1], aw);
               if (rot == 1u) std::swap(rv, av);
               else if (rot == 2u) std::swap(gv, av);
               else if (rot == 3u) std::swap(bv, av);
               if (av < 90u) out_low_a++;
               else if (av >= 166u) out_high_a++;
               out_total++;
               if (av > 13u)
               {
                  const float af = float(av) * (1.f / 255.f);
                  out_srgb_sum[0] += (float(rv) * (1.f / 255.f)) * af;
                  out_srgb_sum[1] += (float(gv) * (1.f / 255.f)) * af;
                  out_srgb_sum[2] += (float(bv) * (1.f / 255.f)) * af;
                  out_wsum += af;
               }
            }
            return;
         }

         if (mode == 6)
         {
            uint32_t r[2] = { rb(7), rb(7) };
            uint32_t g[2] = { rb(7), rb(7) };
            uint32_t b[2] = { rb(7), rb(7) };
            uint32_t a[2] = { rb(7), rb(7) };
            const uint32_t p0 = rb(1), p1 = rb(1);
            r[0] = (r[0] << 1) | p0; r[1] = (r[1] << 1) | p1;
            g[0] = (g[0] << 1) | p0; g[1] = (g[1] << 1) | p1;
            b[0] = (b[0] << 1) | p0; b[1] = (b[1] << 1) | p1;
            a[0] = (a[0] << 1) | p0; a[1] = (a[1] << 1) | p1;
            for (int p = 0; p < 16; p++)
            {
               const uint32_t idx = (p == 0) ? rb(3) : rb(4);
               const uint32_t w = kW4[idx];
               const uint32_t rv = interp(r[0], r[1], w);
               const uint32_t gv = interp(g[0], g[1], w);
               const uint32_t bv = interp(b[0], b[1], w);
               const uint32_t av = interp(a[0], a[1], w);
               if (av < 90u) out_low_a++;
               else if (av >= 166u) out_high_a++;
               out_total++;
               if (av > 13u)
               {
                  const float af = float(av) * (1.f / 255.f);
                  out_srgb_sum[0] += (float(rv) * (1.f / 255.f)) * af;
                  out_srgb_sum[1] += (float(gv) * (1.f / 255.f)) * af;
                  out_srgb_sum[2] += (float(bv) * (1.f / 255.f)) * af;
                  out_wsum += af;
               }
            }
            return;
         }

         // Mode 7: 2 subsets, 6-bit partition, 5-bit RGBA + 1 p-bit each
         bp += 6;
         uint32_t r[4] = {}, g[4] = {}, b[4] = {}, a[4] = {};
         for (int i = 0; i < 4; i++) r[i] = rb(5);
         for (int i = 0; i < 4; i++) g[i] = rb(5);
         for (int i = 0; i < 4; i++) b[i] = rb(5);
         for (int i = 0; i < 4; i++) a[i] = rb(5);
         for (int i = 0; i < 4; i++)
         {
            const uint32_t p = rb(1);
            r[i] = exp8((r[i] << 1) | p, 6);
            g[i] = exp8((g[i] << 1) | p, 6);
            b[i] = exp8((b[i] << 1) | p, 6);
            a[i] = exp8((a[i] << 1) | p, 6);
         }
         for (int s = 0; s < 2; s++)
         {
            const uint32_t a0 = a[s * 2], a1 = a[s * 2 + 1];
            const uint32_t amin = (std::min)(a0, a1), amax = (std::max)(a0, a1);
            if (amax < 90u) out_low_a += 8u;
            else if (amin >= 166u) out_high_a += 8u;
            else
            {
               for (int k = 0; k < 4; k++)
               {
                  const uint32_t av = interp(a0, a1, kW2[k]);
                  if (av < 90u) out_low_a += 2u;
                  else if (av >= 166u) out_high_a += 2u;
               }
            }
            out_total += 8u;
            const float af = 0.5f * float(a0 + a1) * (1.f / 255.f);
            if (af > 0.05f)
            {
               out_srgb_sum[0] += (0.5f * float(r[s * 2] + r[s * 2 + 1]) * (1.f / 255.f)) * af;
               out_srgb_sum[1] += (0.5f * float(g[s * 2] + g[s * 2 + 1]) * (1.f / 255.f)) * af;
               out_srgb_sum[2] += (0.5f * float(b[s * 2] + b[s * 2 + 1]) * (1.f / 255.f)) * af;
               out_wsum += af;
            }
         }
      }

      // Extracts true linear diffuse RGB color from the lowest mip AND captures a mipmapped chain (top mip <= 512px)
      // for lazy D3D12 bindless texture uploads (zero GPU readbacks, 384 MB CPU LRU cap).
      void OnTextureCreated(uintptr_t handle, DXGI_FORMAT fmt, UINT width, UINT height, UINT levels, const MipInitView* mips)
      {
         if (!handle || !mips || width == 0 || height == 0 || levels == 0) return;
         const bool is_bc1 = (fmt == DXGI_FORMAT_BC1_TYPELESS || fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB);
         const bool is_bc2 = (fmt == DXGI_FORMAT_BC2_TYPELESS || fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC2_UNORM_SRGB);
         const bool is_bc3 = (fmt == DXGI_FORMAT_BC3_TYPELESS || fmt == DXGI_FORMAT_BC3_UNORM || fmt == DXGI_FORMAT_BC3_UNORM_SRGB);
         const bool is_bc7 = (fmt == DXGI_FORMAT_BC7_TYPELESS || fmt == DXGI_FORMAT_BC7_UNORM || fmt == DXGI_FORMAT_BC7_UNORM_SRGB);
         const bool is_rgba = (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS || fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
         const bool is_bgra = (fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
         const bool is_bgrx = (fmt == DXGI_FORMAT_B8G8R8X8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB);
         if (!is_bc1 && !is_bc2 && !is_bc3 && !is_bc7 && !is_rgba && !is_bgra && !is_bgrx) return;
         MarkKnownHandle(handle);

         DXGI_FORMAT srv_fmt = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
         if (is_bc1) srv_fmt = DXGI_FORMAT_BC1_UNORM_SRGB;
         else if (is_bc2) srv_fmt = DXGI_FORMAT_BC2_UNORM_SRGB;
         else if (is_bc3) srv_fmt = DXGI_FORMAT_BC3_UNORM_SRGB;
         else if (is_bc7) srv_fmt = DXGI_FORMAT_BC7_UNORM_SRGB;
         else if (is_bgra) srv_fmt = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
         else if (is_bgrx) srv_fmt = DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;

         const bool is_bc = (is_bc1 || is_bc2 || is_bc3 || is_bc7);
         const uint32_t block_bytes = is_bc1 ? 8u : 16u;

         // 1. Extract fast linear fallback albedo from the lowest valid mip (BC1/2/3/7/RGBA/BGRA)
         int last_mip = int(levels) - 1;
         while (last_mip >= 0 && !mips[last_mip].data) last_mip--;
         bool have_avg = false;
         std::array<float, 3> avg = { 0.58f, 0.58f, 0.62f };
         if (last_mip >= 0)
         {
            const UINT lm_w = (std::max)(width >> last_mip, 1u);
            const UINT lm_h = (std::max)(height >> last_mip, 1u);
            const auto* bytes = static_cast<const uint8_t*>(mips[last_mip].data);
            const UINT row_pitch = mips[last_mip].row_pitch;
            auto srgb_to_lin = [](float c) -> float {
               c = std::clamp(c, 0.f, 1.f);
               return std::pow(c, 2.2f);
            };
            auto unpack565 = [](uint16_t v, float out[3]) {
               out[0] = float((v >> 11) & 31) * (1.f / 31.f);
               out[1] = float((v >> 5) & 63) * (1.f / 63.f);
               out[2] = float(v & 31) * (1.f / 31.f);
            };
            float acc[3] = { 0.f, 0.f, 0.f };
            float wsum = 0.f;

            if (is_bc7)
            {
               const UINT bx = (lm_w + 3u) / 4u;
               const UINT by = (lm_h + 3u) / 4u;
               const UINT block_row_bytes = bx * 16u;
               const UINT pitch = (row_pitch >= block_row_bytes) ? row_pitch : block_row_bytes;
               const UINT step_x = (std::max)(1u, bx / 8u);
               const UINT step_y = (std::max)(1u, by / 8u);
               for (UINT yb = 0; yb < by; yb += step_y)
               {
                  for (UINT xb = 0; xb < bx; xb += step_x)
                  {
                     const uint8_t* blk = bytes + size_t(yb) * pitch + size_t(xb) * 16u;
                     uint32_t la = 0, ha = 0, tp = 0;
                     float ssum[3] = {}, bw = 0.f;
                     DecodeBC7BlockSummary(blk, la, ha, tp, ssum, bw);
                     if (bw > 1e-4f)
                     {
                        for (int k = 0; k < 3; k++) acc[k] += srgb_to_lin(ssum[k] / bw) * bw;
                        wsum += bw;
                     }
                  }
               }
            }
            else if (is_bc)
            {
               const UINT bx = (lm_w + 3u) / 4u;
               const UINT by = (lm_h + 3u) / 4u;
               const UINT block_row_bytes = bx * block_bytes;
               const UINT pitch = (row_pitch >= block_row_bytes) ? row_pitch : block_row_bytes;
               const UINT step_x = (std::max)(1u, bx / 8u);
               const UINT step_y = (std::max)(1u, by / 8u);
               for (UINT yb = 0; yb < by; yb += step_y)
               {
                  const UINT mh = (std::min)(lm_h - yb * 4u, 4u);
                  for (UINT xb = 0; xb < bx; xb += step_x)
                  {
                     const UINT mw = (std::min)(lm_w - xb * 4u, 4u);
                     const uint8_t* blk = bytes + size_t(yb) * pitch + size_t(xb) * block_bytes;
                     const uint8_t* cblk = is_bc1 ? blk : (blk + 8);
                     uint16_t c0 = 0, c1 = 0;
                     uint32_t bits = 0;
                     std::memcpy(&c0, cblk + 0, 2);
                     std::memcpy(&c1, cblk + 2, 2);
                     std::memcpy(&bits, cblk + 4, 4);
                     float pal[4][3] = {};
                     unpack565(c0, pal[0]);
                     unpack565(c1, pal[1]);
                     const bool four_color = (!is_bc1) || (c0 > c1);
                     for (int k = 0; k < 3; k++)
                     {
                        pal[2][k] = four_color ? (2.f * pal[0][k] + pal[1][k]) / 3.f : 0.5f * (pal[0][k] + pal[1][k]);
                        pal[3][k] = four_color ? (pal[0][k] + 2.f * pal[1][k]) / 3.f : 0.f;
                     }
                     float apal[8] = {};
                     uint64_t abits = 0;
                     if (is_bc3)
                     {
                        apal[0] = blk[0] / 255.f;
                        apal[1] = blk[1] / 255.f;
                        if (blk[0] > blk[1])
                        {
                           for (int k = 1; k <= 6; k++) apal[1 + k] = ((7 - k) * apal[0] + k * apal[1]) / 7.f;
                        }
                        else
                        {
                           for (int k = 1; k <= 4; k++) apal[1 + k] = ((5 - k) * apal[0] + k * apal[1]) / 5.f;
                           apal[6] = 0.f; apal[7] = 1.f;
                        }
                        for (int k = 0; k < 6; k++) abits |= uint64_t(blk[2 + k]) << (8 * k);
                     }
                     for (UINT y = 0; y < mh; y++)
                     {
                        for (UINT x = 0; x < mw; x++)
                        {
                           const UINT idx = y * 4 + x;
                           const uint32_t ci = (bits >> (idx * 2)) & 3u;
                           float a = 1.f;
                           if (is_bc1 && !four_color && ci == 3u) a = 0.f;
                           else if (is_bc2) a = float((blk[idx >> 1] >> ((idx & 1u) * 4)) & 15u) * (1.f / 15.f);
                           else if (is_bc3) a = apal[(abits >> (idx * 3)) & 7u];
                           if (a <= 0.05f) continue;
                           for (int k = 0; k < 3; k++) acc[k] += srgb_to_lin(pal[ci][k]) * a;
                           wsum += a;
                        }
                     }
                  }
               }
            }
            else
            {
               const UINT pitch = (row_pitch >= lm_w * 4u) ? row_pitch : (lm_w * 4u);
               const UINT step_x = (std::max)(1u, lm_w / 16u);
               const UINT step_y = (std::max)(1u, lm_h / 16u);
               const bool swap_rb = (is_bgra || is_bgrx);
               for (UINT y = 0; y < lm_h; y += step_y)
               {
                  const uint8_t* row = bytes + size_t(y) * pitch;
                  for (UINT x = 0; x < lm_w; x += step_x)
                  {
                     const uint8_t* px = row + x * 4;
                     const float a = is_bgrx ? 1.f : (px[3] / 255.f);
                     if (a <= 0.05f) continue;
                     const float r = (swap_rb ? px[2] : px[0]) / 255.f;
                     const float g = px[1] / 255.f;
                     const float b = (swap_rb ? px[0] : px[2]) / 255.f;
                     acc[0] += srgb_to_lin(r) * a;
                     acc[1] += srgb_to_lin(g) * a;
                     acc[2] += srgb_to_lin(b) * a;
                     wsum += a;
                  }
               }
            }
            if (wsum > 1e-4f)
            {
               avg = {
                  std::clamp(acc[0] / wsum, 0.04f, 0.92f),
                  std::clamp(acc[1] / wsum, 0.04f, 0.92f),
                  std::clamp(acc[2] / wsum, 0.04f, 0.92f)
               };
               have_avg = true;
            }
         }

         // 2. Capture mip chain starting from first_mip where max(w, h) <= 512 for D3D12 bindless diffuse sampling
         UINT first_mip = 0;
         while (first_mip + 1 < levels && (std::max)((std::max)(width >> first_mip, 1u), (std::max)(height >> first_mip, 1u)) > 512u)
            first_mip++;
         const UINT top_w = (std::max)(width >> first_mip, 1u);
         const UINT top_h = (std::max)(height >> first_mip, 1u);
         const bool bc_dims_ok = !is_bc || (top_w >= 4u && top_h >= 4u && (top_w & 3u) == 0u && (top_h & 3u) == 0u);

         const size_t top_est = is_bc
            ? (size_t((top_w + 3u) / 4u) * size_t((top_h + 3u) / 4u) * block_bytes)
            : (size_t(top_w) * size_t(top_h) * 4u);
         std::shared_ptr<CapturedTexture> cap_tex;
         if (bc_dims_ok && top_w <= 2048u && top_h <= 2048u && top_est <= (8ull << 20) && mips[first_mip].data != nullptr)
         {
            auto ct = std::make_shared<CapturedTexture>();
            ct->res_fmt = srv_fmt;
            ct->srv_fmt = srv_fmt;
            ct->width = top_w;
            ct->height = top_h;
            ct->mips.reserve(levels - first_mip);
            for (UINT m = first_mip; m < levels; m++)
            {
               if (!mips[m].data) break;
               const uint32_t mw = (std::max)(width >> m, 1u);
               const uint32_t mh = (std::max)(height >> m, 1u);
               const uint32_t rows = is_bc ? (mh + 3u) / 4u : mh;
               const uint32_t row_bytes = is_bc ? ((mw + 3u) / 4u) * block_bytes : (mw * 4u);
               const uint32_t src_pitch = (mips[m].row_pitch >= row_bytes) ? mips[m].row_pitch : row_bytes;
               MipSlice slice;
               slice.width = mw;
               slice.height = mh;
               slice.row_pitch = row_bytes;
               slice.data.resize(size_t(rows) * row_bytes);
               const auto* src = static_cast<const uint8_t*>(mips[m].data);
               for (uint32_t r = 0; r < rows; r++)
                  std::memcpy(slice.data.data() + size_t(r) * row_bytes, src + size_t(r) * src_pitch, row_bytes);
               ct->total_bytes += slice.data.size();
               ct->mips.push_back(std::move(slice));
            }
            if (!ct->mips.empty() && ct->total_bytes <= (8ull << 20))
            {
               // Detect true alpha-cutout textures (e.g. tree/bush foliage cards & chainlink fences) by scanning up to ~512 blocks of top captured mip:
               // requires >=3% low-alpha (<0.35) AND >=3% opaque (>=0.65) texels so solid walls & all-zero matte masks stay 100% hardware-opaque!
               if (!is_bgrx)
               {
                  const auto& m0 = ct->mips[0];
                  uint64_t total_px = 0, low_a = 0, high_a = 0;
                  if (is_bc)
                  {
                     const uint32_t bx = (m0.width + 3u) / 4u;
                     const uint32_t by = (m0.height + 3u) / 4u;
                     const uint64_t num_blocks = uint64_t(bx) * uint64_t(by);
                     uint64_t step = (std::max)(uint64_t(1), num_blocks / 512ull);
                     if (step > 1ull) step |= 1ull;
                     for (uint64_t bi = 0; bi < num_blocks; bi += step)
                     {
                        const size_t boff = size_t(bi) * block_bytes;
                        if (boff + block_bytes > m0.data.size()) break;
                        const uint8_t* blk = m0.data.data() + boff;
                        if (is_bc1)
                        {
                           uint16_t c0 = 0, c1 = 0; uint32_t bits = 0;
                           std::memcpy(&c0, blk + 0, 2);
                           std::memcpy(&c1, blk + 2, 2);
                           if (c0 > c1) { high_a += 16; total_px += 16; continue; }
                           std::memcpy(&bits, blk + 4, 4);
                           for (int p = 0; p < 16; p++)
                           {
                              const uint32_t ci = (bits >> (p * 2)) & 3u;
                              if (ci == 3u) low_a++; else high_a++;
                              total_px++;
                           }
                        }
                        else if (is_bc2)
                        {
                           for (int p = 0; p < 16; p++)
                           {
                              const uint32_t a4 = (blk[p >> 1] >> ((p & 1) * 4)) & 15u;
                              if (a4 <= 5u) low_a++; else if (a4 >= 10u) high_a++;
                              total_px++;
                           }
                        }
                        else if (is_bc3)
                        {
                           float ap[8] = { blk[0] / 255.f, blk[1] / 255.f };
                           if (blk[0] > blk[1]) { for (int k = 1; k <= 6; k++) ap[1 + k] = ((7 - k) * ap[0] + k * ap[1]) / 7.f; }
                           else { for (int k = 1; k <= 4; k++) ap[1 + k] = ((5 - k) * ap[0] + k * ap[1]) / 5.f; ap[6] = 0.f; ap[7] = 1.f; }
                           uint64_t abits = 0;
                           for (int k = 0; k < 6; k++) abits |= uint64_t(blk[2 + k]) << (8 * k);
                           for (int p = 0; p < 16; p++)
                           {
                              const float a = ap[(abits >> (p * 3)) & 7u];
                              if (a < 0.35f) low_a++; else if (a >= 0.65f) high_a++;
                              total_px++;
                           }
                        }
                        else if (is_bc7)
                        {
                           uint32_t la = 0, ha = 0, tp = 0;
                           float ssum[3] = {}, bw = 0.f;
                           DecodeBC7BlockSummary(blk, la, ha, tp, ssum, bw);
                           low_a += la;
                           high_a += ha;
                           total_px += tp;
                        }
                     }
                  }
                  else
                  {
                     const uint64_t num_px = uint64_t(m0.width) * uint64_t(m0.height);
                     uint64_t step = (std::max)(uint64_t(1), num_px / 4096ull);
                     if (step > 1ull) step |= 1ull;
                     for (uint64_t pi = 0; pi < num_px; pi += step)
                     {
                        const size_t poff = size_t(pi) * 4u;
                        if (poff + 4u > m0.data.size()) break;
                        const uint8_t a = m0.data[poff + 3u];
                        if (a < 90u) low_a++; else if (a >= 166u) high_a++;
                        total_px++;
                     }
                  }
                  ct->has_alpha_cutout = (total_px > 0) && (low_a * 100ull >= total_px * 3ull) && (high_a * 100ull >= total_px * 3ull);
               }
               cap_tex = std::move(ct);
            }
         }

         std::vector<std::shared_ptr<CapturedTexture>> retired; // Freed after the lock is released
         const auto lock = LockCaptureExclusive();
         if (have_avg)
            captured_tex_albedo.insert_or_assign(handle, avg);
         if (cap_tex)
         {
            if (cap_tex->has_alpha_cutout) captured_tex_cutout.insert(handle);
            else captured_tex_cutout.erase(handle);
            stat_cutout_tex = uint32_t(captured_tex_cutout.size());
            auto prev_it = captured_textures.find(handle);
            const size_t prev_sz = (prev_it != captured_textures.end() && prev_it->second) ? prev_it->second->total_bytes : 0;
            size_t projected = total_captured_tex_bytes - (std::min)(total_captured_tex_bytes, prev_sz) + cap_tex->total_bytes;
            if (projected > kMaxCapturedTexBytes)
            {
               // Protect alpha-cutout foliage/fence textures from eviction during long multi-room playtests;
               // evict the oldest non-cutout textures first, falling back to the oldest cutouts only if needed!
               using Item = decltype(captured_textures)::iterator;
               struct Aged { bool cutout; uint64_t age; Item it; };
               std::vector<Aged> by_age;
               by_age.reserve(captured_textures.size());
               for (auto it = captured_textures.begin(); it != captured_textures.end(); ++it)
                  if (it->first != handle && it->second) by_age.push_back({ it->second->has_alpha_cutout, it->second->lru_seq.load(std::memory_order_relaxed), it });
               std::sort(by_age.begin(), by_age.end(), [](const Aged& a, const Aged& b) { return a.cutout != b.cutout ? b.cutout : a.age < b.age; });
               for (const Aged& victim : by_age)
               {
                  // Down to 90%, but a cutout only goes if it has to
                  if (projected <= (victim.cutout ? kMaxCapturedTexBytes : kCapturedTexBytesAfterEviction)) break;
                  const size_t esz = victim.it->second->total_bytes;
                  total_captured_tex_bytes -= (std::min)(total_captured_tex_bytes, esz);
                  projected -= (std::min)(projected, esz);
                  if (evicted_for_gpu_cap.size() < 65536) evicted_for_gpu_cap.push_back(victim.it->first);
                  retired.push_back(std::move(victim.it->second));
                  captured_textures.erase(victim.it);
               }
               has_evicted_for_gpu_cap.store(!evicted_for_gpu_cap.empty(), std::memory_order_release);
            }
            if (projected <= kMaxCapturedTexBytes)
            {
               cap_tex->lru_seq.store(tex_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
               total_captured_tex_bytes = total_captured_tex_bytes - (std::min)(total_captured_tex_bytes, prev_sz) + cap_tex->total_bytes;
               if (prev_it != captured_textures.end()) retired.push_back(std::move(prev_it->second));
               captured_textures.insert_or_assign(handle, std::move(cap_tex));
               stat_captured_textures = uint32_t(captured_textures.size());
            }
         }
      }

      bool GetTextureAlbedo(uintptr_t handle, float out[3])
      {
         if (!handle) return false;
         const auto lock = LockCaptureShared();
         auto it = captured_tex_albedo.find(handle);
         if (it == captured_tex_albedo.end()) return false;
         out[0] = it->second[0]; out[1] = it->second[1]; out[2] = it->second[2];
         return true;
      }

      bool IsTextureAlphaCutout(uintptr_t handle)
      {
         if (!handle) return false;
         const auto lock = LockCaptureShared();
         return captured_tex_cutout.contains(handle);
      }

      void OnBufferDestroyed(uintptr_t handle, bool track_queues = true)
      {
         if (!handle || !MayKnowHandle(handle)) return;
         std::shared_ptr<CapturedTexture> retired_tex; // Both freed after the lock is released
         std::shared_ptr<std::vector<uint8_t>> retired_bytes;
         const auto lock = LockCaptureExclusive();
         captured_tex_albedo.erase(handle);
         captured_tex_cutout.erase(handle);
         stat_cutout_tex = uint32_t(captured_tex_cutout.size());
         bool had_captured = false;
         auto tit = captured_textures.find(handle);
         if (tit != captured_textures.end())
         {
            had_captured = true;
            if (tit->second) total_captured_tex_bytes -= (std::min)(total_captured_tex_bytes, tit->second->total_bytes);
            retired_tex = std::move(tit->second);
            captured_textures.erase(tit);
            stat_captured_textures = uint32_t(captured_textures.size());
         }
         auto it = captured_buffers.find(handle);
         if (it != captured_buffers.end())
         {
            had_captured = true;
            if (it->second.bytes) total_captured_bytes -= (std::min)(total_captured_bytes, it->second.bytes->size());
            retired_bytes = std::move(it->second.bytes);
            captured_buffers.erase(it);
            stat_captured_buffers = uint32_t(captured_buffers.size());
         }
         // Propagate destroyed handles whenever DXR is active or holds live BLAS/bindless/captured state (bounded when DXR is off!)
         if (track_queues || had_captured ||
             stat_static_blas.load(std::memory_order_relaxed) > 0 ||
             stat_bindless_tex.load(std::memory_order_relaxed) > 0)
         {
            if (destroyed_buffers.size() < 65536) destroyed_buffers.push_back(handle);
            else destroyed_overflow.store(true, std::memory_order_release);
            has_destroyed_buffers.store(true, std::memory_order_release);
         }
         if (track_queues)
         {
            if (destroyed_for_recorder.size() < 65536) destroyed_for_recorder.push_back(handle);
            if (destroyed_for_gpu_cap.size() < 65536) destroyed_for_gpu_cap.push_back(handle);
            has_destroyed_for_recorder.store(true, std::memory_order_release);
            has_destroyed_for_gpu_cap.store(true, std::memory_order_release);
         }
      }

      void OnInputLayoutCreated(uintptr_t handle, const D3D11_INPUT_ELEMENT_DESC* elems, UINT count)
      {
         if (!handle || !elems || count == 0) return;
         LayoutInfo info;
         UINT running_offset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
         for (UINT i = 0; i < count; i++)
         {
            const auto& e = elems[i];
            if (e.InputSlot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) continue;
            const UINT off = (e.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT) ? running_offset[e.InputSlot] : e.AlignedByteOffset;
            const UINT fmt_bytes = FormatBytes(e.Format);
            running_offset[e.InputSlot] = off + fmt_bytes;
            if (!e.SemanticName) continue;
            if (_stricmp(e.SemanticName, "POSITION") == 0 && e.SemanticIndex == 0 && !info.valid)
            {
               if (e.Format == DXGI_FORMAT_R32G32B32_FLOAT || e.Format == DXGI_FORMAT_R32G32B32A32_FLOAT || e.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
               {
                  info.pos_slot = e.InputSlot;
                  info.pos_offset = off;
                  info.pos_format = (e.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) ? DXGI_FORMAT_R32G32B32_FLOAT : e.Format;
                  info.valid = true;
               }
            }
            else if (_stricmp(e.SemanticName, "TEXCOORD") == 0 && e.SemanticIndex == 0 && !info.has_uv)
            {
               if (e.Format == DXGI_FORMAT_R32G32_FLOAT || e.Format == DXGI_FORMAT_R16G16_FLOAT ||
                   e.Format == DXGI_FORMAT_R16G16_SNORM || e.Format == DXGI_FORMAT_R16G16_UNORM ||
                   e.Format == DXGI_FORMAT_R32G32B32A32_FLOAT || e.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
               {
                  info.uv_slot = e.InputSlot;
                  info.uv_offset = off;
                  info.uv_format = e.Format;
                  info.has_uv = true;
               }
            }
            else if (_stricmp(e.SemanticName, "NORMAL") == 0 && e.SemanticIndex == 0 && !info.has_norm)
            {
               if (e.Format == DXGI_FORMAT_R32G32B32_FLOAT || e.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                   e.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || e.Format == DXGI_FORMAT_R16G16B16A16_SNORM ||
                   e.Format == DXGI_FORMAT_R8G8B8A8_SNORM || e.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
               {
                  info.norm_slot = e.InputSlot;
                  info.norm_offset = off;
                  info.norm_format = e.Format;
                  info.has_norm = true;
               }
            }
         }
         if (!info.valid) return;
         const auto lock = LockCaptureExclusive();
         captured_layouts[handle] = info;
      }

      void OnInputLayoutDestroyed(uintptr_t handle)
      {
         if (!handle) return;
         const auto lock = LockCaptureExclusive();
         captured_layouts.erase(handle);
      }

      bool GetLayout(uintptr_t handle, LayoutInfo& out)
      {
         const auto lock = LockCaptureShared();
         auto it = captured_layouts.find(handle);
         if (it == captured_layouts.end()) return false;
         out = it->second;
         return out.valid;
      }

      static UINT FormatBytes(DXGI_FORMAT fmt)
      {
         switch (fmt)
         {
         case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: return 16;
         case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: return 12;
         case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM:
         case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_FLOAT: return 8;
         case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM:
         case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
         case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R10G10B10A2_UNORM: return 4;
         case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8G8_UNORM: return 2;
         case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: return 1;
         default: return 16;
         }
      }

      static uint64_t HashTransform(const float t[12])
      {
         uint64_t h = 14695981039346656037ull;
         for (int i = 0; i < 12; i++)
         {
            // Quantize to 0.5 world units / 0.001 matrix tolerance so tiny float jitter reuses same room slot
            const int64_t q = (i % 4 == 3) ? int64_t(std::llround(t[i] * 2.0)) : int64_t(std::llround(t[i] * 1000.0));
            h = (h ^ uint64_t(q)) * 1099511628211ull;
         }
         return h;
      }

      static float DecodeHalf(uint16_t h)
      {
         const int e = (h >> 10) & 31, m = h & 1023;
         const float val = e == 31 ? 0.f : (e ? std::ldexp(1024.f + m, e - 25) : std::ldexp(float(m), -24));
         return (h & 0x8000) ? -val : val;
      }

      static bool DecodeUV(const uint8_t* ptr, size_t avail, DXGI_FORMAT fmt, float out[2])
      {
         switch (fmt)
         {
         case DXGI_FORMAT_R32G32_FLOAT:
         case DXGI_FORMAT_R32G32B32A32_FLOAT:
         {
            if (avail < 8) return false;
            float f[2]; std::memcpy(f, ptr, 8);
            out[0] = std::isfinite(f[0]) ? f[0] : 0.f;
            out[1] = std::isfinite(f[1]) ? f[1] : 0.f;
            return true;
         }
         case DXGI_FORMAT_R16G16_FLOAT:
         case DXGI_FORMAT_R16G16B16A16_FLOAT:
         {
            if (avail < 4) return false;
            uint16_t h[2]; std::memcpy(h, ptr, 4);
            out[0] = DecodeHalf(h[0]);
            out[1] = DecodeHalf(h[1]);
            return true;
         }
         case DXGI_FORMAT_R16G16_SNORM:
         {
            if (avail < 4) return false;
            int16_t s[2]; std::memcpy(s, ptr, 4);
            out[0] = std::clamp(float(s[0]) / 32767.f, -1.f, 1.f);
            out[1] = std::clamp(float(s[1]) / 32767.f, -1.f, 1.f);
            return true;
         }
         case DXGI_FORMAT_R16G16_UNORM:
         {
            if (avail < 4) return false;
            uint16_t u[2]; std::memcpy(u, ptr, 4);
            out[0] = float(u[0]) / 65535.f;
            out[1] = float(u[1]) / 65535.f;
            return true;
         }
         default:
            return false;
         }
      }

      static bool DecodeNormal(const uint8_t* ptr, size_t avail, DXGI_FORMAT fmt, float out[3])
      {
         switch (fmt)
         {
         case DXGI_FORMAT_R32G32B32_FLOAT:
         case DXGI_FORMAT_R32G32B32A32_FLOAT:
         {
            if (avail < 12) return false;
            std::memcpy(out, ptr, 12);
            break;
         }
         case DXGI_FORMAT_R16G16B16A16_FLOAT:
         {
            if (avail < 6) return false;
            uint16_t h[3]; std::memcpy(h, ptr, 6);
            for (int c = 0; c < 3; c++) out[c] = DecodeHalf(h[c]);
            break;
         }
         case DXGI_FORMAT_R16G16B16A16_SNORM:
         {
            if (avail < 6) return false;
            int16_t s[3]; std::memcpy(s, ptr, 6);
            for (int c = 0; c < 3; c++) out[c] = std::clamp(float(s[c]) / 32767.f, -1.f, 1.f);
            break;
         }
         case DXGI_FORMAT_R8G8B8A8_SNORM:
         {
            if (avail < 3) return false;
            int8_t s[3]; std::memcpy(s, ptr, 3);
            for (int c = 0; c < 3; c++) out[c] = std::clamp(float(s[c]) / 127.f, -1.f, 1.f);
            break;
         }
         case DXGI_FORMAT_R10G10B10A2_UNORM:
         {
            if (avail < 4) return false;
            uint32_t v = 0; std::memcpy(&v, ptr, 4);
            out[0] = float((v >> 0) & 1023u) * (2.f / 1023.f) - 1.f;
            out[1] = float((v >> 10) & 1023u) * (2.f / 1023.f) - 1.f;
            out[2] = float((v >> 20) & 1023u) * (2.f / 1023.f) - 1.f;
            break;
         }
         default:
            return false;
         }
         const float len2 = out[0] * out[0] + out[1] * out[1] + out[2] * out[2];
         if (!std::isfinite(len2) || len2 < 1e-8f) return false;
         const float inv = 1.f / std::sqrt(len2);
         out[0] *= inv; out[1] *= inv; out[2] *= inv;
         return true;
      }

      static uint32_t PackOctNormal16(const float n[3])
      {
         const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
         if (!std::isfinite(len) || len < 1e-5f) return kInvalidOctNormal;
         const float nx = n[0] / len, ny = n[1] / len, nz = n[2] / len;
         const float l1 = std::fabs(nx) + std::fabs(ny) + std::fabs(nz);
         float ex = nx / l1, ey = ny / l1;
         if (nz < 0.f)
         {
            const float tx = (1.f - std::fabs(ey)) * (ex >= 0.f ? 1.f : -1.f);
            const float ty = (1.f - std::fabs(ex)) * (ey >= 0.f ? 1.f : -1.f);
            ex = tx; ey = ty;
         }
         const int16_t qx = int16_t(std::clamp(int(std::lround(ex * 32766.f)), -32766, 32766));
         const int16_t qy = int16_t(std::clamp(int(std::lround(ey * 32766.f)), -32766, 32766));
         return uint32_t(uint16_t(qx)) | (uint32_t(uint16_t(qy)) << 16);
      }

      // Returns CPU-writable staging memory that stays valid until the current batch has finished on the GPU
      bool AllocUpload(Device& dev, uint64_t bytes, UploadSlice& out, bool ring_only = false)
      {
         const uint32_t slot = dev.frame_slot % kFramesInFlight;
         const uint64_t offset = (upload_used[slot] + 511ull) & ~511ull; // 512 = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, enough for every use
         Buffer12& ring = upload_ring[slot];
         if (offset + bytes <= kUploadRingBytes &&
             dev.CreateBuffer12(kUploadRingBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, ring, true))
         {
            upload_used[slot] = offset + bytes;
            out = { ring.res.Get(), offset, ring.gpu_va + offset, static_cast<uint8_t*>(ring.mapped) + offset };
            return true;
         }
         if (ring_only) return false;
         Buffer12 own;
         if (!dev.CreateBuffer12(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, own, true)) return false;
         out = { own.res.Get(), 0, own.gpu_va, static_cast<uint8_t*>(own.mapped) };
         trash[dev.frame_slot].push_back(own.res);
         return true;
      }

      // Same result as Device::CreateAndUploadTexture2D, staged through the upload ring. Returns false (with nothing recorded) if it does not fit.
      bool CreateTextureViaRing(Device& dev, const CapturedTexture& cap, ComPtr<ID3D12Resource>& out_tex)
      {
         const UINT mip_count = UINT(cap.mips.size());
         if (!dev.ready || cap.width == 0 || cap.height == 0 || mip_count == 0 || mip_count > 16) return false;
         D3D12_RESOURCE_DESC td = {};
         td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
         td.Width = cap.width;
         td.Height = cap.height;
         td.DepthOrArraySize = 1;
         td.MipLevels = UINT16(mip_count);
         td.Format = cap.res_fmt;
         td.SampleDesc.Count = 1;

         D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[16] = {};
         UINT num_rows[16] = {};
         UINT64 row_sizes[16] = {}, total_bytes = 0;
         dev.dev12->GetCopyableFootprints(&td, 0, mip_count, 0, layouts, num_rows, row_sizes, &total_bytes);
         UploadSlice up;
         if (total_bytes == 0 || total_bytes == UINT64_MAX || !AllocUpload(dev, total_bytes, up, true)) return false;

         D3D12_HEAP_PROPERTIES hp = {};
         hp.Type = D3D12_HEAP_TYPE_DEFAULT;
         ComPtr<ID3D12Resource> tex;
         if (FAILED(dev.dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex)))) return false;

         for (UINT m = 0; m < mip_count; m++)
         {
            const MipSlice& ms = cap.mips[m];
            const size_t row_bytes = size_t(row_sizes[m]);
            for (UINT r = 0; r < num_rows[m]; r++)
            {
               uint8_t* dst = up.mapped + layouts[m].Offset + size_t(r) * layouts[m].Footprint.RowPitch;
               const size_t src_off = size_t(r) * ms.row_pitch;
               const size_t n = src_off < ms.data.size() ? (std::min)(ms.data.size() - src_off, row_bytes) : 0;
               if (n > 0) std::memcpy(dst, ms.data.data() + src_off, n);
               if (n < row_bytes) std::memset(dst + n, 0, row_bytes - n);
            }
            D3D12_TEXTURE_COPY_LOCATION dst_loc = {}, src_loc = {};
            dst_loc.pResource = tex.Get();
            dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_loc.SubresourceIndex = m;
            src_loc.pResource = up.res;
            src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_loc.PlacedFootprint = layouts[m];
            src_loc.PlacedFootprint.Offset += up.offset;
            dev.cmd12->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
         }
         D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
         dev.Transition(tex.Get(), state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         out_tex = std::move(tex);
         return true;
      }

      bool EnsureStaticTriAttr(Device& dev, uint32_t needed_tris, D3D12_RESOURCE_STATES target_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
      {
         if (!static_tri_attr.res)
         {
            const uint32_t cap = (std::max)(kInitTriAttrCapacity, needed_tris);
            static_tri_attr_state = D3D12_RESOURCE_STATE_COMMON;
            if (!dev.CreateBuffer12(uint64_t(cap) * sizeof(TriAttrCPU), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, static_tri_attr))
               return false;
            static_tri_attr_capacity = cap;
            static_tri_attr_count = 0;
            dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, target_state);
            return true;
         }
         if (needed_tris > static_tri_attr_capacity)
         {
            if (needed_tris > kMaxTriAttrCapacity)
            {
               tri_attr_arena_full = true;
               return false;
            }
            const uint32_t new_cap = (std::min)(kMaxTriAttrCapacity, (std::max)(static_tri_attr_capacity * 2u, needed_tris));
            Buffer12 grown;
            if (!dev.CreateBuffer12(uint64_t(new_cap) * sizeof(TriAttrCPU), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, grown))
               return false;
            D3D12_RESOURCE_STATES grown_state = D3D12_RESOURCE_STATE_COMMON;
            if (static_tri_attr_count > 0)
            {
               dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
               dev.Transition(grown.res.Get(), grown_state, D3D12_RESOURCE_STATE_COPY_DEST);
               dev.cmd12->CopyBufferRegion(grown.res.Get(), 0, static_tri_attr.res.Get(), 0, uint64_t(static_tri_attr_count) * sizeof(TriAttrCPU));
            }
            trash[dev.frame_slot].push_back(static_tri_attr.res);
            static_tri_attr = std::move(grown);
            static_tri_attr_state = grown_state;
            static_tri_attr_capacity = new_cap;
         }
         dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, target_state);
         return true;
      }

      uint32_t StaticTriAttrCount() const
      {
         return (std::max)(static_tri_attr_capacity, 1u);
      }

      ID3D12Resource* EnsureDummyVertBuffer(Device& dev)
      {
         if (!dummy_vert_vb.res)
         {
            if (dev.CreateBuffer12(36, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, dummy_vert_vb, true))
               std::memset(dummy_vert_vb.mapped, 0, 36);
         }
         return dummy_vert_vb.res.Get();
      }

      // Creates a DEFAULT-heap table and its mapped staging buffer (no-op once both exist)
      static bool EnsureGpuTable(Device& dev, uint64_t bytes, Buffer12& table, TableStaging& staging)
      {
         if (table.res && staging.upload.res) return true;
         staging.Reset();
         return dev.CreateBuffer12(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, table) &&
                dev.CreateBuffer12(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, staging.upload, true);
      }

      // Records the copy of the used range into VRAM. Can be called any number of times per batch.
      // The GPU reads the staging buffer when the batch executes, so later CPU patches inside the copied range (arena reset / compaction) still arrive.
      static void UploadGpuTable(Device& dev, const Buffer12& table, TableStaging& staging, uint64_t used_bytes)
      {
         if (used_bytes == 0 || !table.res || !staging.upload.res) return;
         // Buffers decay to COMMON after every ExecuteCommandLists. fence_value changes with each submission and never while a batch is recorded.
         const uint64_t batch = dev.fence_value.load(std::memory_order_relaxed);
         if (staging.batch != batch)
         {
            staging.batch = batch;
            staging.gpu_state = D3D12_RESOURCE_STATE_COMMON;
         }
         dev.Transition(table.res.Get(), staging.gpu_state, D3D12_RESOURCE_STATE_COPY_DEST);
         dev.cmd12->CopyBufferRegion(table.res.Get(), 0, staging.upload.res.Get(), 0, (std::min)(used_bytes, table.size));
         dev.Transition(table.res.Get(), staging.gpu_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      }

      bool EnsureInstanceMeta(Device& dev)
      {
         const uint32_t slot = dev.frame_slot % kFramesInFlight;
         return EnsureGpuTable(dev, uint64_t(kMaxTlasInstances) * sizeof(InstanceMetaCPU), instance_meta[slot], instance_meta_staging[slot]);
      }

      bool EnsureDynSubmeshes(Device& dev)
      {
         const uint32_t slot = dev.frame_slot % kFramesInFlight;
         return EnsureGpuTable(dev, uint64_t(kMaxDynSubmeshes) * sizeof(SubmeshMetaCPU), dyn_submeshes[slot], dyn_submeshes_staging[slot]);
      }

      // Lazily extracts static TEXCOORD0 UVs for a dynamic character submesh (1:1 TRIANGLELIST draw order)
      // and appends them into the unified static_tri_attr arena (zero per-frame UV copies!).
      uint32_t EnsureDynamicSubmeshUVs(Device& dev, const BlasKey& key, uint32_t tri_count)
      {
         if (tri_count == 0 || !key.uv_vb || key.uv_stride == 0 || key.uv_format == DXGI_FORMAT_UNKNOWN)
            return UINT32_MAX;

         if (auto it = dyn_uv_cache.find(key); it != dyn_uv_cache.end())
         {
            it->second.last_seen_frame = frame_counter;
            if (it->second.failed || it->second.tri_count < tri_count) return UINT32_MAX;
            return it->second.tri_attr_offset;
         }
         if (!CanBuild(BuildKind::Uv, uint64_t(tri_count) * sizeof(TriAttrCPU))) return UINT32_MAX;
         const BuildTimer timer(budget.ns);

         std::shared_ptr<std::vector<uint8_t>> uv_bytes, ib_bytes;
         {
            const auto lock = LockCaptureShared();
            auto uit = captured_buffers.find(key.uv_vb);
            if (uit == captured_buffers.end() || !uit->second.bytes) return UINT32_MAX;
            uit->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            uv_bytes = uit->second.bytes;
            if (key.ib)
            {
               auto iit = captured_buffers.find(key.ib);
               if (iit == captured_buffers.end() || !iit->second.bytes) return UINT32_MAX;
               iit->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
               ib_bytes = iit->second.bytes;
            }
         }

         if (key.uv_vb_offset >= uv_bytes->size())
         {
            dyn_uv_cache.emplace(key, DynUvEntry{ UINT32_MAX, 0, key.uv_vb, key.ib, true });
            return UINT32_MAX;
         }
         const uint32_t max_verts = uint32_t((uv_bytes->size() - key.uv_vb_offset) / key.uv_stride);
         if (max_verts == 0)
         {
            dyn_uv_cache.emplace(key, DynUvEntry{ UINT32_MAX, 0, key.uv_vb, key.ib, true });
            return UINT32_MAX;
         }

         auto read_idx = [&](UINT pos) -> uint32_t
         {
            if (!ib_bytes)
            {
               const uint32_t v = key.start_index + pos;
               return (v < max_verts) ? v : UINT32_MAX;
            }
            if (key.ib_format == DXGI_FORMAT_R16_UINT)
            {
               const size_t o = size_t(key.start_index + pos) * 2;
               if (o + 2 > ib_bytes->size()) return UINT32_MAX;
               uint16_t v = 0; std::memcpy(&v, ib_bytes->data() + o, 2);
               const int64_t r = int64_t(v) + key.base_vertex;
               return (r >= 0 && r < int64_t(max_verts)) ? uint32_t(r) : UINT32_MAX;
            }
            else
            {
               const size_t o = size_t(key.start_index + pos) * 4;
               if (o + 4 > ib_bytes->size()) return UINT32_MAX;
               uint32_t v = 0; std::memcpy(&v, ib_bytes->data() + o, 4);
               const int64_t r = int64_t(v) + key.base_vertex;
               return (r >= 0 && r < int64_t(max_verts)) ? uint32_t(r) : UINT32_MAX;
            }
         };

         // Emit EXACTLY tri_count entries in Stream-Output TRIANGLELIST order (never skipping degenerate tris!)
         std::vector<TriAttrCPU> attrs(tri_count);
         bool any_uv = false;
         for (uint32_t t = 0; t < tri_count; t++)
         {
            TriAttrCPU& ta = attrs[t];
            ta.n0 = ta.n1 = ta.n2 = kInvalidOctNormal;
            float* dst_uv[3] = { ta.uv0, ta.uv1, ta.uv2 };
            for (int k = 0; k < 3; k++)
            {
               const uint32_t vi = read_idx(t * 3u + UINT(k));
               if (vi == UINT32_MAX) continue;
               const size_t off = size_t(key.uv_vb_offset) + size_t(vi) * key.uv_stride + key.uv_offset;
               if (off < uv_bytes->size() && DecodeUV(uv_bytes->data() + off, uv_bytes->size() - off, key.uv_format, dst_uv[k]))
                  any_uv = true;
            }
         }

         budget.uv++; // Everything past this point did the full extraction, whether or not it yields UVs
         if (!any_uv)
         {
            dyn_uv_cache.emplace(key, DynUvEntry{ UINT32_MAX, 0, key.uv_vb, key.ib, true });
            return UINT32_MAX;
         }

         const uint32_t attr_off = static_tri_attr_count;
         const uint64_t attr_bytes = uint64_t(tri_count) * sizeof(TriAttrCPU);
         UploadSlice up_attr;
         if (!EnsureStaticTriAttr(dev, attr_off + tri_count, D3D12_RESOURCE_STATE_COPY_DEST) || !AllocUpload(dev, attr_bytes, up_attr))
         {
            if (static_tri_attr.res)
               dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            return UINT32_MAX;
         }
         std::memcpy(up_attr.mapped, attrs.data(), size_t(attr_bytes));
         dev.cmd12->CopyBufferRegion(static_tri_attr.res.Get(), uint64_t(attr_off) * sizeof(TriAttrCPU), up_attr.res, up_attr.offset, attr_bytes);
         dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         static_tri_attr_count = attr_off + tri_count;
         live_tri_attrs += tri_count;
         stat_tri_attrs = static_tri_attr_count;
         budget.bytes += attr_bytes;
         hitch_uv_built.fetch_add(1, std::memory_order_relaxed);

         dyn_uv_cache.emplace(key, DynUvEntry{ attr_off, tri_count, key.uv_vb, key.ib, false, frame_counter });
         return attr_off;
      }

      // Populates per-frame dyn_submeshes[frame_slot] with contiguous [skin_subs..., hair_subs...]
      // and updates Slot 0 / Slot 1 dynamic submesh table ranges for EmitTLAS / WriteCurrentInstanceMeta.
      bool BuildSubmeshTable(Device& dev,
         const std::vector<RecordedDynamicSubmesh>& skin_subs,
         const std::vector<RecordedDynamicSubmesh>& hair_subs,
         uint32_t& out_skin_start, uint32_t& out_skin_count,
         uint32_t& out_hair_start, uint32_t& out_hair_count)
      {
         out_skin_start = out_skin_count = out_hair_start = out_hair_count = 0;
         if (!EnsureDynSubmeshes(dev)) return false;

         const uint32_t slot = dev.frame_slot % kFramesInFlight;
         auto* dst = static_cast<SubmeshMetaCPU*>(dyn_submeshes_staging[slot].upload.mapped);
         dst[0] = SubmeshMetaCPU{};

         uint32_t write_idx = 0;
         if (!budget_per_frame) budget = {};

         auto emit_list = [&](const std::vector<RecordedDynamicSubmesh>& src, uint32_t& start, uint32_t& count)
         {
            start = write_idx;
            for (const auto& s : src)
            {
               if (write_idx >= kMaxDynSubmeshes) break;
               if (s.tri_count == 0) continue;
               SubmeshMetaCPU m;
               m.first_tri = s.first_tri;
               m.end_tri = s.first_tri + s.tri_count;
               m.albedo[0] = s.albedo[0];
               m.albedo[1] = s.albedo[1];
               m.albedo[2] = s.albedo[2];
               m.flags = s.flags & 5u; // Preserve bit 0 (is_hair) and bit 2 (true character vs swaying foliage)
               m.tex_index = EnsureBindlessTexture(dev, s.tex_handle);
               if ((s.flags & 2u) != 0u)
                  m.tri_attr_offset = EnsureDynamicSubmeshUVs(dev, s.uv_key, s.tri_count);
               // Tag alpha-cutout dynamic submeshes in skin_blas (e.g. wind-swaying Courtyard tree foliage cards!)
               // with bit 1 so RTReflections alpha-tests individual leaves instead of committing opaque diamond quads!
               // Not for characters: the alpha of a face is a mask for its skin shading, and it is 0 all over the whites of the eyes and the lashes. The game's skin
               // shaders never discard. Tested as a cutout, rays go through the eyes into the dark head, and reflections show an iris in a black hole.
               // Only a draw that is recorded with bit 3 has alpha that means opacity.
               const bool alpha_is_opacity = (s.flags & 4u) == 0u || (s.flags & 8u) != 0u;
               if (alpha_is_opacity && (m.flags & 1u) == 0u && m.tex_index > 0u && m.tri_attr_offset != UINT32_MAX && IsTextureAlphaCutout(s.tex_handle))
                  m.flags |= 2u;
               dst[write_idx++] = m;
            }
            count = write_idx - start;
         };

         emit_list(skin_subs, out_skin_start, out_skin_count);
         emit_list(hair_subs, out_hair_start, out_hair_count);

         skin_submesh_start = out_skin_start;
         skin_submesh_count = out_skin_count;
         hair_submesh_start = out_hair_start;
         hair_submesh_count = out_hair_count;
         UploadGpuTable(dev, dyn_submeshes[slot], dyn_submeshes_staging[slot], uint64_t((std::max)(write_idx, 1u)) * sizeof(SubmeshMetaCPU)); // At least the default entry
         return true;
      }

      // Copies cached_tlas_metas (with updated Slot 0 / Slot 1 dynamic submesh ranges) into instance_meta[frame_slot]
      // without rebuilding TLAS (used in Reflections when no forward hair BLAS was emitted).
      bool WriteCurrentInstanceMeta(Device& dev)
      {
         const uint32_t slot = dev.frame_slot % kFramesInFlight;
         if (!EnsureInstanceMeta(dev))
            return false;
         if (cached_skin_slot >= 0 && size_t(cached_skin_slot) < cached_tlas_metas.size())
         {
            auto& m = cached_tlas_metas[cached_skin_slot];
            m.tri_attr_offset = skin_submesh_start;
            m.tex_index = skin_submesh_count;
            m.mat_flags = 0u;
         }
         if (cached_hair_slot >= 0 && size_t(cached_hair_slot) < cached_tlas_metas.size())
         {
            auto& m = cached_tlas_metas[cached_hair_slot];
            m.tri_attr_offset = hair_submesh_start;
            m.tex_index = hair_submesh_count;
            m.mat_flags = 4u;
         }
         if (!cached_tlas_metas.empty())
         {
            const size_t used_bytes = cached_tlas_metas.size() * sizeof(InstanceMetaCPU);
            std::memcpy(instance_meta_staging[slot].upload.mapped, cached_tlas_metas.data(), used_bytes);
            UploadGpuTable(dev, instance_meta[slot], instance_meta_staging[slot], used_bytes);
         }
         return true;
      }

      // Lazily uploads a captured CPU mip chain into the persistent D3D12 bindless texture table (1..kMaxBindlessTex-1).
      uint32_t EnsureBindlessTexture(Device& dev, uintptr_t tex_handle)
      {
         if (!tex_handle) return 0;
         bound_dev = &dev;
         if (auto it = gpu_textures.find(tex_handle); it != gpu_textures.end())
         {
            it->second.last_used_frame = frame_counter;
            // Bump CPU cache LRU timestamp on periodic use so shared school foliage/props never age out!
            if ((frame_counter & 31u) == 0u)
            {
               const auto lock = LockCaptureShared();
               if (auto cit = captured_textures.find(tex_handle); cit != captured_textures.end() && cit->second)
                  cit->second->lru_seq.store(tex_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            }
            return it->second.slot;
         }
         if (!CanBuild(BuildKind::Tex)) return 0;

         std::shared_ptr<CapturedTexture> cap;
         {
            const auto lock = LockCaptureShared();
            auto it = captured_textures.find(tex_handle);
            if (it == captured_textures.end() || !it->second || it->second->mips.empty()) return 0;
            it->second->lru_seq.store(tex_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            cap = it->second;
         }
         if (!CanBuild(BuildKind::Tex, cap->total_bytes)) return 0;
         const BuildTimer timer(budget.ns);

         uint32_t slot = 0;
         if (!free_bindless_slots.empty())
         {
            slot = free_bindless_slots.back();
            free_bindless_slots.pop_back();
         }
         else
         {
            // LRU-evict the oldest unused slot whose GPU commands have safely retired
            auto victim = gpu_textures.end();
            uint64_t oldest_frame = UINT64_MAX;
            for (auto it = gpu_textures.begin(); it != gpu_textures.end(); ++it)
            {
               if (it->second.last_used_frame + kFramesInFlight < frame_counter && it->second.last_used_frame < oldest_frame)
               {
                  oldest_frame = it->second.last_used_frame;
                  victim = it;
               }
            }
            if (victim == gpu_textures.end()) return 0;
            slot = victim->second.slot;
            if (victim->second.tex) trash[dev.frame_slot].push_back(victim->second.tex);
            dev.WriteBindlessSRV(slot, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, 1);
            gpu_textures.erase(victim);
         }

         ComPtr<ID3D12Resource> tex, upload;
         if (!CreateTextureViaRing(dev, *cap, tex) &&
             !dev.CreateAndUploadTexture2D(cap->res_fmt, cap->srv_fmt, cap->width, cap->height, cap->mips, tex, upload))
         {
            free_bindless_slots.push_back(slot);
            stat_bindless_tex = uint32_t(gpu_textures.size());
            return 0;
         }
         if (upload) trash[dev.frame_slot].push_back(upload);
         dev.WriteBindlessSRV(slot, tex.Get(), cap->srv_fmt, uint32_t(cap->mips.size()));
         gpu_textures.emplace(tex_handle, BindlessEntry{ slot, std::move(tex), frame_counter });
         stat_bindless_tex = uint32_t(gpu_textures.size());
         budget.tex++;
         budget.bytes += cap->total_bytes;
         hitch_tex_built.fetch_add(1, std::memory_order_relaxed);
         return slot;
      }

      bool EnsureScratch(Device& dev, uint64_t bytes)
      {
         bytes = (std::max)(bytes, 16ull << 20);
         if (scratch.res && scratch.size >= bytes) return true;
         if (scratch.res) trash[dev.frame_slot].push_back(scratch.res);
         scratch.Reset();
         return dev.CreateBuffer12(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, scratch);
      }

      // Safely reclaims static_tri_attr arena together with blas_cache, dyn_uv_cache & room_cache via deferred GPU trash
      void ResetTriAttrArena(Device& dev, bool clear_dyn_submesh_tex = false)
      {
         if (static_tri_attr.res)
            trash[dev.frame_slot].push_back(static_tri_attr.res);
         static_tri_attr.Reset();
         static_tri_attr_state = D3D12_RESOURCE_STATE_COMMON;
         static_tri_attr_count = 0;
         static_tri_attr_capacity = 0;
         live_tri_attrs = 0;
         tri_attr_arena_full = false;
         stat_tri_attrs = 0;

         for (auto& [k, sb] : blas_cache)
            if (sb.blas.res) trash[dev.frame_slot].push_back(sb.blas.res);
         blas_cache.clear();
         dyn_uv_cache.clear();
         room_cache.clear();
         stat_static_blas = 0;
         tlas_topology_dirty = true;
         cached_tlas_valid = false;

         // Invalidate any tri_attr_offset (and optionally tex_index) already written for this frame in BuildSubmeshTable
         const uint32_t dslot = dev.frame_slot % kFramesInFlight;
         if (dyn_submeshes_staging[dslot].upload.mapped)
         {
            auto* dst = static_cast<SubmeshMetaCPU*>(dyn_submeshes_staging[dslot].upload.mapped);
            const uint32_t end_idx = (std::min)(kMaxDynSubmeshes, (std::max)(skin_submesh_start + skin_submesh_count, hair_submesh_start + hair_submesh_count));
            for (uint32_t i = 0; i < end_idx; i++)
            {
               dst[i].tri_attr_offset = UINT32_MAX;
               dst[i].flags &= ~2u;
               if (clear_dyn_submesh_tex) dst[i].tex_index = 0;
            }
         }
      }

      // Frees arena space held by BLASes and UV slices that nothing has used for kTriAttrPruneUnseenFrames and that no retained pose needs
      void PruneUnseenTriAttrs(Device& dev)
      {
         std::unordered_set<BlasKey, BlasKeyHash> retained;
         retained.reserve(room_cache.size());
         for (const auto& [rk, ri] : room_cache) retained.insert(ri.key);
         for (auto it = blas_cache.begin(); it != blas_cache.end();)
         {
            auto& sb = it->second;
            if (sb.failed || sb.tri_attr_offset == UINT32_MAX || sb.last_seen_frame + kTriAttrPruneUnseenFrames >= frame_counter || retained.contains(it->first)) { ++it; continue; }
            live_tri_attrs -= (std::min)(live_tri_attrs, sb.tri_count);
            if (sb.blas.res) trash[dev.frame_slot].push_back(sb.blas.res);
            it = blas_cache.erase(it);
         }
         for (auto it = dyn_uv_cache.begin(); it != dyn_uv_cache.end();)
         {
            const auto& de = it->second;
            if (de.failed || de.tri_attr_offset == UINT32_MAX || de.last_seen_frame + kTriAttrPruneUnseenFrames >= frame_counter) { ++it; continue; }
            live_tri_attrs -= (std::min)(live_tri_attrs, de.tri_count);
            it = dyn_uv_cache.erase(it);
         }
         stat_static_blas = uint32_t(blas_cache.size());
      }

      // Copies every live slice into a new, tightly packed arena on the GPU. Acceleration structures never reference the arena,
      // so all BLASes, UV entries and room poses survive; only their tri_attr_offset changes.
      bool CompactTriAttrArena(Device& dev)
      {
         uint64_t live = 0;
         for (const auto& [k, sb] : blas_cache) if (!sb.failed && sb.tri_attr_offset != UINT32_MAX) live += sb.tri_count;
         for (const auto& [k, de] : dyn_uv_cache) if (!de.failed && de.tri_attr_offset != UINT32_MAX) live += de.tri_count;
         if (!static_tri_attr.res || live >= static_tri_attr_count) return false;

         const uint32_t new_cap = uint32_t((std::min)(uint64_t(kMaxTriAttrCapacity), (std::max)(uint64_t(kInitTriAttrCapacity), live + live / 2u)));
         Buffer12 packed;
         D3D12_RESOURCE_STATES packed_state = D3D12_RESOURCE_STATE_COMMON;
         if (!dev.CreateBuffer12(uint64_t(new_cap) * sizeof(TriAttrCPU), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, packed_state, packed))
            return false;
         dev.Transition(packed.res.Get(), packed_state, D3D12_RESOURCE_STATE_COPY_DEST);
         dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_COPY_SOURCE);

         std::unordered_map<uint32_t, uint32_t> moved;
         moved.reserve(blas_cache.size() + dyn_uv_cache.size());
         uint32_t cursor = 0;
         auto move_slice = [&](uint32_t& offset, uint32_t tris)
         {
            dev.cmd12->CopyBufferRegion(packed.res.Get(), uint64_t(cursor) * sizeof(TriAttrCPU), static_tri_attr.res.Get(), uint64_t(offset) * sizeof(TriAttrCPU), uint64_t(tris) * sizeof(TriAttrCPU));
            moved.emplace(offset, cursor);
            offset = cursor;
            cursor += tris;
         };
         for (auto& [k, sb] : blas_cache) if (!sb.failed && sb.tri_attr_offset != UINT32_MAX) move_slice(sb.tri_attr_offset, sb.tri_count);
         for (auto& [k, de] : dyn_uv_cache) if (!de.failed && de.tri_attr_offset != UINT32_MAX) move_slice(de.tri_attr_offset, de.tri_count);

         trash[dev.frame_slot].push_back(static_tri_attr.res);
         static_tri_attr = std::move(packed);
         static_tri_attr_state = packed_state;
         dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
         static_tri_attr_count = cursor;
         static_tri_attr_capacity = new_cap;
         live_tri_attrs = cursor;
         stat_tri_attrs = cursor;
         cached_tlas_valid = false; // Room poses pick up their new offsets in this BuildTLAS call

         // BuildSubmeshTable already wrote this frame's table with the old offsets
         const uint32_t dslot = dev.frame_slot % kFramesInFlight;
         if (dyn_submeshes_staging[dslot].upload.mapped)
         {
            auto* dst = static_cast<SubmeshMetaCPU*>(dyn_submeshes_staging[dslot].upload.mapped);
            const uint32_t end_idx = (std::min)(kMaxDynSubmeshes, (std::max)(skin_submesh_start + skin_submesh_count, hair_submesh_start + hair_submesh_count));
            for (uint32_t i = 0; i < end_idx; i++)
            {
               const uint32_t old_off = dst[i].tri_attr_offset;
               if (old_off == UINT32_MAX) continue;
               const auto it = moved.find(old_off);
               dst[i].tri_attr_offset = (it != moved.end()) ? it->second : UINT32_MAX;
            }
         }
         return true;
      }

      // Runs only when the append-only arena is genuinely near its hard cap: drops dead slices, then long-unseen ones, never live ones
      void ReclaimTriAttrArena(Device& dev)
      {
         auto dead_tris = [&] { return (static_tri_attr_count > live_tri_attrs) ? (static_tri_attr_count - live_tri_attrs) : 0u; };
         if (dead_tris() < static_tri_attr_count / 4u) PruneUnseenTriAttrs(dev);
         if (dead_tris() >= static_tri_attr_count / 8u) CompactTriAttrArena(dev);
         tri_attr_arena_full = false; // Set again by the next allocation that still does not fit
         tri_attr_next_reclaim = frame_counter + kTriAttrReclaimCooldown;
      }

      // Deferred GPU-safe full cache reset (used when destroyed-handle queue overflows so reused pointers can never alias stale BLAS/textures)
      void SafeFullCacheReset(Device& dev)
      {
         bound_dev = &dev;
         const uint32_t fslot = dev.frame_slot % kFramesInFlight;
         for (auto& [h, e] : gpu_textures)
         {
            if (e.tex) trash[dev.frame_slot].push_back(e.tex);
            pending_free_bindless_slots[fslot].push_back(e.slot);
         }
         gpu_textures.clear();
         stat_bindless_tex = 0;

         ResetTriAttrArena(dev, true);
         {
            const auto lock = LockCaptureExclusive();
            destroyed_buffers.clear();
            has_destroyed_buffers.store(false, std::memory_order_relaxed);
         }
         prev_skin_verts = 0;
         prev_hair_verts = 0;
         prev_skin_topo_hash = 0;
         prev_hair_topo_hash = 0;
         skin_refit_age = 0;
         hair_refit_age = 0;
         tlas_topology_dirty = true;
         cached_tlas_valid = false;
      }

      void RetireDestroyedBuffers(Device& dev)
      {
         if (!has_destroyed_buffers.load(std::memory_order_acquire)) return;
         std::vector<uintptr_t> dead;
         {
            const auto lock = LockCaptureExclusive();
            has_destroyed_buffers.store(false, std::memory_order_relaxed);
            dead.swap(destroyed_buffers);
         }
         if (dead.empty()) return;
         std::unordered_set<uintptr_t> dead_set(dead.begin(), dead.end());
         bool retired_any = false;
         bool retired_tex = false;
         for (auto it = gpu_textures.begin(); it != gpu_textures.end();)
         {
            if (dead_set.contains(it->first))
            {
               bound_dev = &dev;
               if (it->second.tex) trash[dev.frame_slot].push_back(it->second.tex);
               pending_free_bindless_slots[dev.frame_slot % kFramesInFlight].push_back(it->second.slot);
               it = gpu_textures.erase(it);
               retired_tex = true;
            }
            else ++it;
         }
         if (retired_tex)
         {
            stat_bindless_tex = uint32_t(gpu_textures.size());
            cached_tlas_valid = false;
         }
         for (auto it = blas_cache.begin(); it != blas_cache.end();)
         {
            const auto& sb = it->second;
            if (dead_set.contains(sb.vb) || (sb.ib && dead_set.contains(sb.ib)) ||
                (sb.uv_vb && dead_set.contains(sb.uv_vb)) || (sb.norm_vb && dead_set.contains(sb.norm_vb)))
            {
               if (!sb.failed && sb.tri_attr_offset != UINT32_MAX)
                  live_tri_attrs -= (std::min)(live_tri_attrs, sb.tri_count);
               if (sb.blas.res) trash[dev.frame_slot].push_back(sb.blas.res);
               it = blas_cache.erase(it);
               retired_any = true;
            }
            else ++it;
         }
         for (auto it = dyn_uv_cache.begin(); it != dyn_uv_cache.end();)
         {
            const auto& de = it->second;
            if ((de.uv_vb && dead_set.contains(de.uv_vb)) || (de.ib && dead_set.contains(de.ib)))
            {
               if (!de.failed && de.tri_attr_offset != UINT32_MAX)
                  live_tri_attrs -= (std::min)(live_tri_attrs, de.tri_count);
               it = dyn_uv_cache.erase(it);
               retired_any = true;
            }
            else ++it;
         }
         for (auto it = room_cache.begin(); it != room_cache.end();)
         {
            const auto& k = it->second.key;
            if (dead_set.contains(k.vb) || (k.ib && dead_set.contains(k.ib)) ||
                (k.uv_vb && dead_set.contains(k.uv_vb)) || (k.norm_vb && dead_set.contains(k.norm_vb)))
            {
               it = room_cache.erase(it);
               retired_any = true;
            }
            else
            {
               if (it->second.tex_handle && dead_set.contains(it->second.tex_handle))
               {
                  it->second.tex_handle = 0;
                  it->second.meta.tex_index = 0;
                  cached_tlas_valid = false;
               }
               ++it;
            }
         }
         if (retired_any)
         {
            tlas_topology_dirty = true;
            cached_tlas_valid = false;
            // Reclaim static_tri_attr arena cleanly when all static BLASes & dynamic UV entries are retired (e.g. map switch)
            if (blas_cache.empty() && dyn_uv_cache.empty() && static_tri_attr.res && static_tri_attr_count > 0)
            {
               ResetTriAttrArena(dev);
            }
         }
         stat_static_blas = uint32_t(blas_cache.size());
      }

      // Extracts compacted float3 local positions, uint32 triangle-list indices, and optional per-triangle UVs & octahedral normals
      // from captured VB/IB bytes. Shared by both live BuildStaticBlas() and offline snapshot ExportSceneBinary().
      bool ExtractStaticMesh(const BlasKey& key, std::vector<float>& pos3, std::vector<uint32_t>& indices, bool* hard_fail = nullptr, std::vector<TriAttrCPU>* out_attrs = nullptr, uint32_t* out_mat_flags = nullptr)
      {
         std::shared_ptr<std::vector<uint8_t>> vb_bytes, ib_bytes, uv_bytes, norm_bytes;
         {
            const auto lock = LockCaptureShared();
            auto vit = captured_buffers.find(key.vb);
            if (vit == captured_buffers.end() || !vit->second.bytes) return false;
            vit->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            vb_bytes = vit->second.bytes;
            if (key.ib)
            {
               auto iit = captured_buffers.find(key.ib);
               if (iit == captured_buffers.end() || !iit->second.bytes) return false;
               iit->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
               ib_bytes = iit->second.bytes;
            }
            if (out_attrs && key.uv_vb && key.uv_stride > 0 && key.uv_format != DXGI_FORMAT_UNKNOWN)
            {
               if (key.uv_vb == key.vb) uv_bytes = vb_bytes;
               else if (auto uit = captured_buffers.find(key.uv_vb); uit != captured_buffers.end() && uit->second.bytes)
               {
                  uit->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                  uv_bytes = uit->second.bytes;
               }
            }
            if (out_attrs && key.norm_vb && key.norm_stride > 0 && key.norm_format != DXGI_FORMAT_UNKNOWN)
            {
               if (key.norm_vb == key.vb) norm_bytes = vb_bytes;
               else if (key.norm_vb == key.uv_vb && uv_bytes) norm_bytes = uv_bytes;
               else if (auto nit = captured_buffers.find(key.norm_vb); nit != captured_buffers.end() && nit->second.bytes)
               {
                  nit->second.lru_seq.store(capture_lru_clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                  norm_bytes = nit->second.bytes;
               }
            }
         }

         if (key.stride == 0 || key.vb_offset + key.pos_offset + 6 > vb_bytes->size()) { if (hard_fail) *hard_fail = true; return false; }

         indices.clear();
         const uint32_t max_verts = uint32_t((vb_bytes->size() - key.vb_offset) / key.stride);
         if (max_verts < 3) { if (hard_fail) *hard_fail = true; return false; }

         auto read_idx = [&](UINT pos) -> uint32_t
         {
            if (!ib_bytes) return key.start_index + pos;
            if (key.ib_format == DXGI_FORMAT_R16_UINT)
            {
               const size_t o = size_t(key.start_index + pos) * 2;
               if (o + 2 > ib_bytes->size()) return UINT32_MAX;
               uint16_t v = 0; std::memcpy(&v, ib_bytes->data() + o, 2);
               if (v == 0xFFFF) return UINT32_MAX;
               const int64_t r = int64_t(v) + key.base_vertex;
               return (r >= 0 && r < int64_t(max_verts)) ? uint32_t(r) : UINT32_MAX;
            }
            else
            {
               const size_t o = size_t(key.start_index + pos) * 4;
               if (o + 4 > ib_bytes->size()) return UINT32_MAX;
               uint32_t v = 0; std::memcpy(&v, ib_bytes->data() + o, 4);
               if (v == 0xFFFFFFFFu) return UINT32_MAX;
               const int64_t r = int64_t(v) + key.base_vertex;
               return (r >= 0 && r < int64_t(max_verts)) ? uint32_t(r) : UINT32_MAX;
            }
         };

         if (key.is_strip)
         {
            if (key.index_count < 3) { if (hard_fail) *hard_fail = true; return false; }
            indices.reserve(size_t(key.index_count - 2) * 3);
            for (UINT i = 0; i + 2 < key.index_count; i++)
            {
               uint32_t i0 = read_idx(i), i1 = read_idx(i + 1), i2 = read_idx(i + 2);
               if (i0 == UINT32_MAX || i1 == UINT32_MAX || i2 == UINT32_MAX) continue;
               if (i0 == i1 || i1 == i2 || i0 == i2) continue;
               if (i & 1) std::swap(i1, i2);
               indices.push_back(i0); indices.push_back(i1); indices.push_back(i2);
            }
         }
         else
         {
            const UINT tris = key.index_count / 3;
            indices.reserve(size_t(tris) * 3);
            for (UINT t = 0; t < tris; t++)
            {
               const uint32_t i0 = read_idx(t * 3), i1 = read_idx(t * 3 + 1), i2 = read_idx(t * 3 + 2);
               if (i0 == UINT32_MAX || i1 == UINT32_MAX || i2 == UINT32_MAX) continue;
               if (i0 == i1 || i1 == i2 || i0 == i2) continue;
               indices.push_back(i0); indices.push_back(i1); indices.push_back(i2);
            }
         }

         if (indices.size() < 3) { if (hard_fail) *hard_fail = true; return false; }

         // Extract per-triangle UVs & octahedral normals in the EXACT emitted triangle order (matches PrimitiveIndex() & barycentrics 1:1!)
         if (out_attrs)
         {
            out_attrs->clear();
            uint32_t mflags = 0;
            const bool want_uv = (uv_bytes != nullptr);
            const bool want_norm = (norm_bytes != nullptr);
            if (want_uv || want_norm)
            {
               const size_t tri_cnt = indices.size() / 3;
               out_attrs->resize(tri_cnt);
               bool any_uv = false, any_norm = false;
               for (size_t t = 0; t < tri_cnt; t++)
               {
                  const uint32_t vi[3] = { indices[t * 3 + 0], indices[t * 3 + 1], indices[t * 3 + 2] };
                  TriAttrCPU& ta = (*out_attrs)[t];
                  if (want_uv)
                  {
                     float* dst_uv[3] = { ta.uv0, ta.uv1, ta.uv2 };
                     for (int k = 0; k < 3; k++)
                     {
                        const size_t off = size_t(key.uv_vb_offset) + size_t(vi[k]) * key.uv_stride + key.uv_offset;
                        if (off < uv_bytes->size() && DecodeUV(uv_bytes->data() + off, uv_bytes->size() - off, key.uv_format, dst_uv[k]))
                           any_uv = true;
                     }
                  }
                  if (want_norm)
                  {
                     uint32_t* dst_n[3] = { &ta.n0, &ta.n1, &ta.n2 };
                     for (int k = 0; k < 3; k++)
                     {
                        const size_t off = size_t(key.norm_vb_offset) + size_t(vi[k]) * key.norm_stride + key.norm_offset;
                        float n3[3] = {};
                        if (off < norm_bytes->size() && DecodeNormal(norm_bytes->data() + off, norm_bytes->size() - off, key.norm_format, n3))
                        {
                           *dst_n[k] = PackOctNormal16(n3);
                           if (*dst_n[k] != kInvalidOctNormal) any_norm = true;
                        }
                     }
                  }
               }
               if (any_uv) mflags |= 1u;
               if (any_norm) mflags |= 2u;
               if (mflags == 0) out_attrs->clear();
            }
            if (out_mat_flags) *out_mat_flags = mflags;
         }

         uint32_t min_v = UINT32_MAX, max_v = 0;
         for (uint32_t idx : indices) { min_v = (std::min)(min_v, idx); max_v = (std::max)(max_v, idx); }
         const uint32_t vcount = max_v - min_v + 1;
         pos3.resize(size_t(vcount) * 3);
         for (uint32_t v = 0; v < vcount; v++)
         {
            const size_t off = size_t(key.vb_offset) + size_t(min_v + v) * key.stride + key.pos_offset;
            if (key.pos_format == DXGI_FORMAT_R16G16B16A16_FLOAT)
            {
               if (off + 6 > vb_bytes->size()) { if (hard_fail) *hard_fail = true; return false; }
               uint16_t h[3]; std::memcpy(h, vb_bytes->data() + off, 6);
               for (int c = 0; c < 3; c++) pos3[size_t(v) * 3 + c] = DecodeHalf(h[c]);
            }
            else
            {
               if (off + 12 > vb_bytes->size()) { if (hard_fail) *hard_fail = true; return false; }
               float f[3]; std::memcpy(f, vb_bytes->data() + off, 12);
               for (int c = 0; c < 3; c++) pos3[size_t(v) * 3 + c] = std::isfinite(f[c]) ? f[c] : 0.f;
            }
         }
         if (min_v > 0) for (uint32_t& idx : indices) idx -= min_v;
         return true;
      }

      // Exports the current room_cache static meshes + instances + constants into a compact binary scene file
      // for offline GPU replay & regression testing in tests/dxr_replay.cpp (caller holds exec_mutex!).
      bool ExportSceneBinary(const std::filesystem::path& path, const ConstantsCPU& constants, uint32_t skin_verts, uint32_t hair_verts, uint32_t mask_counts[4] = nullptr)
      {
         struct MeshData { std::vector<float> pos3; std::vector<uint32_t> indices; };
         std::unordered_map<BlasKey, uint32_t, BlasKeyHash> mesh_map;
         std::vector<MeshData> meshes;
         std::vector<SceneDumpInstance> insts;
         insts.reserve(room_cache.size());
         if (mask_counts) std::memset(mask_counts, 0, sizeof(uint32_t) * 4);

         for (const auto& [rk, ri] : room_cache)
         {
            auto bit = blas_cache.find(ri.key);
            if (bit == blas_cache.end() || bit->second.failed || !bit->second.blas.res) continue;
            uint32_t midx = 0;
            auto mit = mesh_map.find(ri.key);
            if (mit == mesh_map.end())
            {
               MeshData md;
               if (!ExtractStaticMesh(ri.key, md.pos3, md.indices)) continue;
               midx = uint32_t(meshes.size());
               mesh_map.emplace(ri.key, midx);
               meshes.push_back(std::move(md));
            }
            else midx = mit->second;

            SceneDumpInstance di;
            di.mesh_index = midx;
            di.instance_mask = ri.instance_mask ? ri.instance_mask : 0x03u;
            std::memcpy(di.transform, ri.transform, sizeof(di.transform));
            std::memcpy(di.albedo, ri.meta.albedo, sizeof(di.albedo));
            di.flags = ri.meta.flags;
            insts.push_back(di);
            if (mask_counts) mask_counts[di.instance_mask & 3u]++;
         }

         SceneDumpHeader hdr;
         hdr.mesh_count = uint32_t(meshes.size());
         hdr.instance_count = uint32_t(insts.size());
         hdr.skin_vert_count = skin_verts;
         hdr.hair_vert_count = hair_verts;
         hdr.constants = constants;

         std::ofstream out(path, std::ios::binary);
         if (!out) return false;
         out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
         for (const auto& m : meshes)
         {
            const uint32_t vc = uint32_t(m.pos3.size() / 3);
            const uint32_t ic = uint32_t(m.indices.size());
            out.write(reinterpret_cast<const char*>(&vc), 4);
            out.write(reinterpret_cast<const char*>(&ic), 4);
            out.write(reinterpret_cast<const char*>(m.pos3.data()), m.pos3.size() * sizeof(float));
            out.write(reinterpret_cast<const char*>(m.indices.data()), m.indices.size() * sizeof(uint32_t));
         }
         if (!insts.empty())
            out.write(reinterpret_cast<const char*>(insts.data()), insts.size() * sizeof(SceneDumpInstance));
         return out.good();
      }

      // Upload size of a static BLAS before its bytes are read (3 unique vertices per triangle, so it errs high)
      static uint64_t EstimateBlasUploadBytes(const BlasKey& key)
      {
         const uint64_t tris = key.is_strip ? (key.index_count > 2 ? key.index_count - 2 : 0) : key.index_count / 3;
         return tris * (3 * 12 + 3 * 4 + ((key.uv_vb || key.norm_vb) ? sizeof(TriAttrCPU) : 0));
      }

      // Builds a static BLAS on D3D12 from captured VB/IB bytes and uploads per-triangle UV/normal attributes (returns true if BLAS is ready)
      bool BuildStaticBlas(Device& dev, const BlasKey& key, StaticBlas& out)
      {
         std::vector<float> pos3;
         std::vector<uint32_t> indices;
         std::vector<TriAttrCPU> tri_attrs;
         uint32_t mat_flags = 0;
         bool hard_fail = false;
         if (!ExtractStaticMesh(key, pos3, indices, &hard_fail, &tri_attrs, &mat_flags))
         {
            if (hard_fail) out.failed = true;
            return false;
         }
         const uint32_t vcount = uint32_t(pos3.size() / 3);
         if (vcount > 0)
         {
            out.aabb_min[0] = out.aabb_max[0] = pos3[0];
            out.aabb_min[1] = out.aabb_max[1] = pos3[1];
            out.aabb_min[2] = out.aabb_max[2] = pos3[2];
            for (uint32_t v = 1; v < vcount; v++)
            {
               const float x = pos3[size_t(v) * 3 + 0];
               const float y = pos3[size_t(v) * 3 + 1];
               const float z = pos3[size_t(v) * 3 + 2];
               out.aabb_min[0] = (std::min)(out.aabb_min[0], x);
               out.aabb_min[1] = (std::min)(out.aabb_min[1], y);
               out.aabb_min[2] = (std::min)(out.aabb_min[2], z);
               out.aabb_max[0] = (std::max)(out.aabb_max[0], x);
               out.aabb_max[1] = (std::max)(out.aabb_max[1], y);
               out.aabb_max[2] = (std::max)(out.aabb_max[2], z);
            }
            out.has_aabb = true;
         }

         // Upload vertices & indices into staging memory that lives until this batch finishes on the GPU
         const uint64_t vb_sz = uint64_t(pos3.size()) * sizeof(float);
         const uint64_t ib_sz = uint64_t(indices.size()) * sizeof(uint32_t);
         UploadSlice up_vb, up_ib;
         if (!AllocUpload(dev, vb_sz, up_vb) || !AllocUpload(dev, ib_sz, up_ib)) return false;
         std::memcpy(up_vb.mapped, pos3.data(), size_t(vb_sz));
         std::memcpy(up_ib.mapped, indices.data(), size_t(ib_sz));

         D3D12_RAYTRACING_GEOMETRY_DESC gd = {};
         gd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
         gd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
         gd.Triangles.VertexBuffer = { up_vb.gpu_va, 12 };
         gd.Triangles.VertexCount = vcount;
         gd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
         gd.Triangles.IndexBuffer = up_ib.gpu_va;
         gd.Triangles.IndexCount = UINT(indices.size());
         gd.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

         D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
         inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
         inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
         inputs.NumDescs = 1;
         inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
         inputs.pGeometryDescs = &gd;

         D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
         dev.dev12->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
         if (info.ResultDataMaxSizeInBytes == 0 || !EnsureScratch(dev, info.ScratchDataSizeInBytes))
         {
            return false;
         }
         if (!dev.CreateBuffer12(info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, out.blas))
         {
            return false;
         }

         D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = {};
         bd.Inputs = inputs;
         bd.ScratchAccelerationStructureData = scratch.gpu_va;
         bd.DestAccelerationStructureData = out.blas.gpu_va;
         dev.cmd12->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
         {
            BarrierBatch bb(dev.cmd12.Get());
            bb.UAV(out.blas.res.Get());
            bb.UAV(scratch.res.Get());
         }

         budget.bytes += vb_sz + ib_sz;
         out.tri_count = uint32_t(indices.size() / 3);
         out.tri_attr_offset = UINT32_MAX;
         out.mat_flags = 0;

         // Upload per-triangle UV + octahedral normal slice into unified GPU attribute arena
         if (!tri_attrs.empty() && mat_flags != 0)
         {
            const uint32_t tri_cnt = uint32_t(tri_attrs.size());
            const uint32_t attr_off = static_tri_attr_count;
            const uint64_t attr_bytes = uint64_t(tri_cnt) * sizeof(TriAttrCPU);
            UploadSlice up_attr;
            if (EnsureStaticTriAttr(dev, attr_off + tri_cnt, D3D12_RESOURCE_STATE_COPY_DEST) && AllocUpload(dev, attr_bytes, up_attr))
            {
               std::memcpy(up_attr.mapped, tri_attrs.data(), size_t(attr_bytes));
               dev.cmd12->CopyBufferRegion(static_tri_attr.res.Get(), uint64_t(attr_off) * sizeof(TriAttrCPU), up_attr.res, up_attr.offset, attr_bytes);
               dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
               static_tri_attr_count = attr_off + tri_cnt;
               live_tri_attrs += tri_cnt;
               stat_tri_attrs = static_tri_attr_count;
               out.tri_attr_offset = attr_off;
               out.mat_flags = mat_flags;
               budget.bytes += attr_bytes;
            }
            else if (static_tri_attr.res)
            {
               dev.Transition(static_tri_attr.res.Get(), static_tri_attr_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
         }
         return true;
      }

      // Shared dynamic clip-space -> world-space BLAS unpacker (used for both GBuffer skinned bodies and forward hair/blouses!)
      bool BuildDynamicBlas(Device& dev, ID3D12PipelineState* unpack_pso, SharedTexture& clip_tex, uint32_t vert_count, uint32_t max_verts, uint32_t min_blas_bytes, D3D12_GPU_VIRTUAL_ADDRESS cb_gpu_va, Buffer12& out_vb, D3D12_RESOURCE_STATES& vb_state, Buffer12& out_blas, bool& out_flag, bool& out_ever_built, std::atomic<uint32_t>& out_stat, uint32_t& prev_verts, uint64_t topo_hash, uint64_t& prev_topo_hash, uint32_t& refit_age, uint32_t srv_slot, uint32_t uav_slot)
      {
         const bool was_valid = out_flag;
         out_flag = false;
         vert_count = (std::min)(vert_count, max_verts);
         vert_count = (vert_count / 3) * 3;
         out_stat = vert_count;
         if (vert_count < 3 || !unpack_pso || !clip_tex.tex12)
         {
            prev_verts = 0;
            prev_topo_hash = 0;
            refit_age = 0;
            return false;
         }

         if (!out_vb.res || out_vb.size < uint64_t(max_verts) * 12ull)
         {
            vb_state = D3D12_RESOURCE_STATE_COMMON;
            if (!dev.CreateBuffer12(uint64_t(max_verts) * 12ull, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, out_vb))
            {
               prev_verts = 0;
               prev_topo_hash = 0;
               refit_age = 0;
               return false;
            }
         }

         {
            BarrierBatch bb(dev.cmd12.Get());
            bb.Transition(clip_tex.tex12.Get(), clip_tex.state12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            bb.Transition(out_vb.res.Get(), vb_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
         }
         D3D12_SHADER_RESOURCE_VIEW_DESC srvd = {};
         srvd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
         srvd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
         srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
         srvd.Texture2D.MipLevels = 1;
         dev.dev12->CreateShaderResourceView(clip_tex.tex12.Get(), &srvd, dev.CpuHandle(srv_slot));

         D3D12_UNORDERED_ACCESS_VIEW_DESC uavd = {};
         uavd.Format = DXGI_FORMAT_UNKNOWN;
         uavd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
         uavd.Buffer.NumElements = max_verts;
         uavd.Buffer.StructureByteStride = 12;
         dev.dev12->CreateUnorderedAccessView(out_vb.res.Get(), nullptr, &uavd, dev.CpuHandle(uav_slot));

         dev.cmd12->SetPipelineState(unpack_pso);
         dev.cmd12->SetComputeRootConstantBufferView(0, cb_gpu_va);
         dev.cmd12->SetComputeRootDescriptorTable(2, dev.GpuHandle(srv_slot));
         dev.cmd12->SetComputeRootDescriptorTable(3, dev.GpuHandle(uav_slot));
         // Per-triangle unpack dispatch: every thread validates all 3 verts of a triangle together!
         const uint32_t tri_count = vert_count / 3u;
         dev.cmd12->Dispatch((tri_count + 63u) / 64u, 1, 1);

         dev.Transition(out_vb.res.Get(), vb_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

         auto restore_vb_common = [&]()
         {
            dev.Transition(out_vb.res.Get(), vb_state, D3D12_RESOURCE_STATE_COMMON);
         };

         D3D12_RAYTRACING_GEOMETRY_DESC gd = {};
         gd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
         gd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
         gd.Triangles.VertexBuffer = { out_vb.gpu_va, 12 };
         gd.Triangles.VertexCount = vert_count;
         gd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;

         D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
         inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
         inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
                      | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
         inputs.NumDescs = 1;
         inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
         inputs.pGeometryDescs = &gd;

         // Query prebuild info WITHOUT PERFORM_UPDATE so D3D12 returns both ScratchDataSizeInBytes and UpdateScratchDataSizeInBytes
         D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
         dev.dev12->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
         if (info.ResultDataMaxSizeInBytes == 0)
         {
            prev_verts = 0;
            prev_topo_hash = 0;
            refit_age = 0;
            restore_vb_common();
            return false;
         }

         constexpr uint32_t kMaxRefitFrames = 64; // Periodic full rebuild keeps BVH traversal optimal as characters walk
         const bool can_refit = was_valid && out_ever_built && out_blas.res
                             && (prev_verts == vert_count) && (prev_topo_hash == topo_hash)
                             && (refit_age < kMaxRefitFrames)
                             && (out_blas.size >= info.ResultDataMaxSizeInBytes)
                             && (info.UpdateScratchDataSizeInBytes > 0);

         D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = {};
         if (can_refit)
         {
            if (!EnsureScratch(dev, info.UpdateScratchDataSizeInBytes))
            {
               prev_verts = 0;
               prev_topo_hash = 0;
               refit_age = 0;
               restore_vb_common();
               return false;
            }
            inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            bd.SourceAccelerationStructureData = out_blas.gpu_va;
            bd.DestAccelerationStructureData = out_blas.gpu_va;
            refit_age++;
         }
         else
         {
            if (!EnsureScratch(dev, info.ScratchDataSizeInBytes))
            {
               prev_verts = 0;
               prev_topo_hash = 0;
               refit_age = 0;
               restore_vb_common();
               return false;
            }
            if (!out_blas.res || out_blas.size < info.ResultDataMaxSizeInBytes)
            {
               if (out_blas.res) trash[dev.frame_slot].push_back(out_blas.res);
               out_blas.Reset();
               out_ever_built = false;
               prev_verts = 0;
               prev_topo_hash = 0;
               refit_age = 0;
               if (!dev.CreateBuffer12((std::max)(info.ResultDataMaxSizeInBytes, uint64_t(min_blas_bytes)), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, out_blas))
               {
                  restore_vb_common();
                  return false;
               }
            }
            bd.SourceAccelerationStructureData = 0;
            bd.DestAccelerationStructureData = out_blas.gpu_va;
            prev_verts = vert_count;
            prev_topo_hash = topo_hash;
            refit_age = 0;
            // Full BLAS rebuild or realloc marks TLAS topology dirty so TLAS rebuilds cleanly
            tlas_topology_dirty = true;
            cached_tlas_valid = false;
         }

         bd.Inputs = inputs;
         bd.ScratchAccelerationStructureData = scratch.gpu_va;
         if (can_refit) dev.UAVBarrier(out_blas.res.Get());
         dev.cmd12->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
         {
            BarrierBatch bb(dev.cmd12.Get());
            bb.UAV(out_blas.res.Get());
            bb.UAV(scratch.res.Get());
            bb.Transition(out_vb.res.Get(), vb_state, D3D12_RESOURCE_STATE_COMMON);
         }

         out_flag = true;
         out_ever_built = true;
         return true;
      }

      bool BuildSkinnedBlas(Device& dev, ID3D12PipelineState* unpack_pso, SharedTexture& clip_tex, uint32_t vert_count, D3D12_GPU_VIRTUAL_ADDRESS cb_gpu_va, uint64_t topo_hash = 0)
      {
         return BuildDynamicBlas(dev, unpack_pso, clip_tex, vert_count, kMaxSkinVertices, 16u << 20, cb_gpu_va, skin_vb, skin_vb_state, skin_blas, has_skin_blas, skin_blas_ever_built, stat_skin_verts, prev_skin_verts, topo_hash, prev_skin_topo_hash, skin_refit_age, 0, 16);
      }

      bool BuildHairBlas(Device& dev, ID3D12PipelineState* unpack_pso, SharedTexture& clip_tex, uint32_t vert_count, D3D12_GPU_VIRTUAL_ADDRESS cb_gpu_va, uint64_t topo_hash = 0)
      {
         return BuildDynamicBlas(dev, unpack_pso, clip_tex, vert_count, kMaxHairVertices, 8u << 20, cb_gpu_va, hair_vb, hair_vb_state, hair_blas, has_hair_blas, hair_blas_ever_built, stat_hair_verts, prev_hair_verts, topo_hash, prev_hair_topo_hash, hair_refit_age, 64, 80);
      }

      // Emits TLAS from current room_cache + persistent Slot 0 (skin_blas) + persistent Slot 1 (hair_blas)
      // Uses ALLOW_UPDATE + PERFORM_UPDATE refit when topology is unchanged, and reuses PreLight's cached static instance list in Reflections!
      bool EmitTLAS(Device& dev, bool include_hair, bool require_static = false)
      {
         const bool was_tlas_valid = has_tlas;
         has_tlas = false;
         // Guarantee static_tri_attr exists and is in NON_PIXEL_SHADER_RESOURCE so tTriAttr SRV is always valid!
         if (!EnsureStaticTriAttr(dev, 1, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
            return false;
         const uint32_t slot = dev.frame_slot;
         if (!dev.CreateBuffer12(uint64_t(kMaxTlasInstances) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, instance_descs[slot], true) ||
             !EnsureInstanceMeta(dev))
            return false;

         auto* descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(instance_descs[slot].mapped);
         auto* metas = static_cast<InstanceMetaCPU*>(instance_meta_staging[slot].upload.mapped);
         uint32_t count = 0;

         const bool need_skin_slot = (skin_blas_ever_built && skin_blas.res != nullptr);
         const bool need_hair_slot = (hair_blas_ever_built && hair_blas.res != nullptr);
         const bool can_reuse_cached = cached_tlas_valid && !tlas_topology_dirty
                                    && (need_skin_slot == (cached_skin_slot >= 0))
                                    && (need_hair_slot == (cached_hair_slot >= 0));

         if (can_reuse_cached)
         {
            // Fast path (Reflections & steady frames): patch only dynamic Slot 0 / Slot 1 mask, gpu_va & submesh ranges and memcpy!
            if (cached_skin_slot >= 0)
            {
               auto& d = cached_tlas_descs[cached_skin_slot];
               d.InstanceMask = (has_skin_blas && skin_blas.res) ? 0x04 : 0x00;
               d.AccelerationStructure = skin_blas.gpu_va;
               auto& m = cached_tlas_metas[cached_skin_slot];
               m.tri_attr_offset = skin_submesh_start;
               m.tex_index = skin_submesh_count;
               m.mat_flags = 0u;
            }
            if (cached_hair_slot >= 0)
            {
               auto& d = cached_tlas_descs[cached_hair_slot];
               d.InstanceMask = (include_hair && has_hair_blas && hair_blas.res) ? 0x04 : 0x00;
               d.AccelerationStructure = hair_blas.gpu_va;
               auto& m = cached_tlas_metas[cached_hair_slot];
               m.tri_attr_offset = hair_submesh_start;
               m.tex_index = hair_submesh_count;
               m.mat_flags = 4u;
            }
            count = uint32_t(cached_tlas_descs.size());
            if (count > 0)
            {
               std::memcpy(descs, cached_tlas_descs.data(), size_t(count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
               std::memcpy(metas, cached_tlas_metas.data(), size_t(count) * sizeof(InstanceMetaCPU));
            }
         }
         else
         {
            cached_tlas_descs.clear();
            cached_tlas_metas.clear();
            cached_skin_slot = -1;
            cached_hair_slot = -1;
            cached_static_count = 0;

            // Persistent Slot 0: Dynamic Skinned Character Body BLAS (once built; mask 0x04 when active, 0x00 when empty)
            if (need_skin_slot)
            {
               D3D12_RAYTRACING_INSTANCE_DESC d = {};
               d.Transform[0][0] = d.Transform[1][1] = d.Transform[2][2] = 1.f;
               d.InstanceID = count;
               d.InstanceMask = has_skin_blas ? 0x04 : 0x00;
               // Only dynamic character BLAS runs inline non-opaque self-overlap filtering; all 450+ static stage/terrain BLASes stay hardware-opaque!
               d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE | D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
               d.AccelerationStructure = skin_blas.gpu_va;
               cached_skin_slot = int(count);
               cached_tlas_descs.push_back(d);
               cached_tlas_metas.push_back({ { 0.48f, 0.44f, 0.43f }, 1.f, skin_submesh_start, skin_submesh_count, 0u, 0u });
               count++;
            }

            // Persistent Slot 1: Dynamic Forward Character Hair & Translucent Cloth BLAS (once built; mask 0x04 only in Reflections!)
            if (need_hair_slot && count < kMaxTlasInstances)
            {
               D3D12_RAYTRACING_INSTANCE_DESC d = {};
               d.Transform[0][0] = d.Transform[1][1] = d.Transform[2][2] = 1.f;
               d.InstanceID = count;
               d.InstanceMask = (include_hair && has_hair_blas) ? 0x04 : 0x00;
               d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
               d.AccelerationStructure = hair_blas.gpu_va;
               cached_hair_slot = int(count);
               cached_tlas_descs.push_back(d);
               cached_tlas_metas.push_back({ { 0.22f, 0.20f, 0.25f }, 1.f, hair_submesh_start, hair_submesh_count, 4u, 0u });
               count++;
            }

            // Static room instances (0x01 = shadow casters, 0x02 = GBuffer-only like grass/flower billboards, 0x03 = both)
            for (const auto& [rk, ri] : room_cache)
            {
               if (count >= kMaxTlasInstances) break;
               auto it = blas_cache.find(ri.key);
               if (it == blas_cache.end() || it->second.failed || !it->second.blas.res) continue;
               D3D12_RAYTRACING_INSTANCE_DESC d = {};
               std::memcpy(d.Transform, ri.transform, sizeof(d.Transform));
               d.InstanceID = count;
               d.InstanceMask = ri.instance_mask ? ri.instance_mask : 0x03;
               d.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
               if ((ri.meta.mat_flags & 8u) != 0u)
                  d.Flags |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
               d.AccelerationStructure = it->second.blas.gpu_va;
               cached_tlas_descs.push_back(d);
               cached_tlas_metas.push_back(ri.meta);
               cached_static_count++;
               count++;
            }

            if (count > 0)
            {
               std::memcpy(descs, cached_tlas_descs.data(), size_t(count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
               std::memcpy(metas, cached_tlas_metas.data(), size_t(count) * sizeof(InstanceMetaCPU));
               cached_tlas_valid = true;
            }
         }

         stat_tlas_instances = count;
         if (count == 0 || (require_static && cached_static_count == 0))
         {
            prev_tlas_count = 0;
            tlas_refit_age = 0;
            tlas_topology_dirty = true;
            return false;
         }
         UploadGpuTable(dev, instance_meta[slot], instance_meta_staging[slot], uint64_t(count) * sizeof(InstanceMetaCPU));

         D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
         inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
         inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE
                      | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
         inputs.NumDescs = count;
         inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
         inputs.InstanceDescs = instance_descs[slot].gpu_va;

         // Query prebuild info WITHOUT PERFORM_UPDATE so D3D12 reports both build and update scratch sizes
         D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
         dev.dev12->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
         if (info.ResultDataMaxSizeInBytes == 0) return false;

         constexpr uint32_t kMaxTlasRefitFrames = 64;
         const bool can_refit = !tlas_topology_dirty && was_tlas_valid && tlas.res
                             && (count == prev_tlas_count) && (tlas_refit_age < kMaxTlasRefitFrames)
                             && (tlas.size >= info.ResultDataMaxSizeInBytes)
                             && (info.UpdateScratchDataSizeInBytes > 0);

         D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = {};
         if (can_refit)
         {
            if (!EnsureScratch(dev, info.UpdateScratchDataSizeInBytes)) return false;
            inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
            bd.SourceAccelerationStructureData = tlas.gpu_va;
            bd.DestAccelerationStructureData = tlas.gpu_va;
            tlas_refit_age++;
         }
         else
         {
            if (!EnsureScratch(dev, info.ScratchDataSizeInBytes)) return false;
            if (!tlas.res || tlas.size < info.ResultDataMaxSizeInBytes)
            {
               if (tlas.res) trash[slot].push_back(tlas.res);
               tlas.Reset();
               if (!dev.CreateBuffer12((std::max)(info.ResultDataMaxSizeInBytes, 4ull << 20), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, tlas))
                  return false;
            }
            bd.SourceAccelerationStructureData = 0;
            bd.DestAccelerationStructureData = tlas.gpu_va;
            prev_tlas_count = count;
            tlas_refit_age = 0;
            tlas_topology_dirty = false;
         }

         bd.Inputs = inputs;
         bd.ScratchAccelerationStructureData = scratch.gpu_va;
         if (can_refit) dev.UAVBarrier(tlas.res.Get());
         dev.cmd12->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
         {
            BarrierBatch bb(dev.cmd12.Get());
            bb.UAV(tlas.res.Get());
            bb.UAV(scratch.res.Get());
         }
         has_tlas = true;
         return true;
      }

      // Returns true iff all 8 world-space AABB corners lie strictly inside the current view frustum (with safety margin)
      // and the AABB center is within 25 m (2500 world units), proving the engine would have drawn this rigid object if still there!
      static bool IsInstanceStrictlyInFrustum(const StaticBlas& sb, const float t[12], const float cam_pos[3], const float cam_w2p[16])
      {
         if (!sb.has_aabb || !cam_w2p) return false;
         float wmin[3] = {}, wmax[3] = {};
         for (int corner = 0; corner < 8; corner++)
         {
            const float lx = (corner & 1) ? sb.aabb_max[0] : sb.aabb_min[0];
            const float ly = (corner & 2) ? sb.aabb_max[1] : sb.aabb_min[1];
            const float lz = (corner & 4) ? sb.aabb_max[2] : sb.aabb_min[2];
            const float wx = t[0] * lx + t[1] * ly + t[2] * lz + t[3];
            const float wy = t[4] * lx + t[5] * ly + t[6] * lz + t[7];
            const float wz = t[8] * lx + t[9] * ly + t[10] * lz + t[11];
            if (corner == 0)
            {
               wmin[0] = wmax[0] = wx;
               wmin[1] = wmax[1] = wy;
               wmin[2] = wmax[2] = wz;
            }
            else
            {
               wmin[0] = (std::min)(wmin[0], wx); wmax[0] = (std::max)(wmax[0], wx);
               wmin[1] = (std::min)(wmin[1], wy); wmax[1] = (std::max)(wmax[1], wy);
               wmin[2] = (std::min)(wmin[2], wz); wmax[2] = (std::max)(wmax[2], wz);
            }
            const float cx = wx * cam_w2p[0] + wy * cam_w2p[4] + wz * cam_w2p[8]  + cam_w2p[12];
            const float cy = wx * cam_w2p[1] + wy * cam_w2p[5] + wz * cam_w2p[9]  + cam_w2p[13];
            const float cz = wx * cam_w2p[2] + wy * cam_w2p[6] + wz * cam_w2p[10] + cam_w2p[14];
            const float cw = wx * cam_w2p[3] + wy * cam_w2p[7] + wz * cam_w2p[11] + cam_w2p[15];
            if (!std::isfinite(cw) || cw <= 10.f) return false;
            const float inv_w = 1.f / cw;
            const float nx = cx * inv_w;
            const float ny = cy * inv_w;
            const float nz = cz * inv_w;
            if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz)) return false;
            if (std::fabs(nx) > 0.85f || std::fabs(ny) > 0.85f || nz < 0.01f || nz > 0.995f)
               return false;
         }
         const float dx = 0.5f * (wmin[0] + wmax[0]) - cam_pos[0];
         const float dy = 0.5f * (wmin[1] + wmax[1]) - cam_pos[1];
         const float dz = 0.5f * (wmin[2] + wmax[2]) - cam_pos[2];
         return (dx * dx + dy * dy + dz * dz) <= (2500.f * 2500.f);
      }

      // Updates BLAS cache & 360-degree room cache and builds/refits the per-frame PreLight TLAS
      bool BuildTLAS(Device& dev, uint64_t frame_index, const float cam_pos[3], const std::vector<RecordedInstance>& frame_instances, const float* cam_w2p = nullptr, bool scene_changed = false)
      {
         if (destroyed_overflow.exchange(false, std::memory_order_acq_rel))
            SafeFullCacheReset(dev);
         else
            RetireDestroyedBuffers(dev);
         if (!budget_per_frame) budget = {};
         if (scene_changed)
         {
            burst_frames_left = 30u;
            tlas_topology_dirty = true;
            cached_tlas_valid = false;
            prev_skin_verts = 0;
            prev_hair_verts = 0;
            prev_skin_topo_hash = 0;
            prev_hair_topo_hash = 0;
            skin_refit_age = 0;
            hair_refit_age = 0;
         }

         // Forget retained poses on teleport / map switch / cutscene shot change (> 2500 world units = 25 m jump).
         // BLASes and their attributes stay: a shot change usually shows the same room again on the next frame.
         if (has_last_cam)
         {
            const float dx = cam_pos[0] - last_cam_pos[0], dy = cam_pos[1] - last_cam_pos[1], dz = cam_pos[2] - last_cam_pos[2];
            if (dx * dx + dy * dy + dz * dz > 2500.f * 2500.f)
            {
               room_cache.clear();
               // Force clean rebuild (never refit) across teleports / scene cuts!
               tlas_topology_dirty = true;
               cached_tlas_valid = false;
               prev_skin_verts = 0;
               prev_hair_verts = 0;
               prev_skin_topo_hash = 0;
               prev_hair_topo_hash = 0;
               skin_refit_age = 0;
               hair_refit_age = 0;
            }
         }
         std::memcpy(last_cam_pos, cam_pos, sizeof(last_cam_pos));
         has_last_cam = true;

         // The attribute arena is append-only: reclaim it once it is full or > 85% of its hard cap
         if (static_tri_attr_count > 0 && frame_counter >= tri_attr_next_reclaim &&
             (tri_attr_arena_full || static_tri_attr_count > (kMaxTriAttrCapacity / 100u) * 85u))
            ReclaimTriAttrArena(dev);

         // Build newly seen static BLASes (rate-limited per frame) and update room cache keyed by (BlasKey, transform_hash)
         // so identical hallway wall/window bays NEVER overwrite each other when one moves off-screen!
         uint32_t missing_this_frame = 0;
         for (const auto& inst : frame_instances)
         {
            auto it = blas_cache.find(inst.key);
            if (it == blas_cache.end())
            {
               if (CanBuild(BuildKind::Blas, EstimateBlasUploadBytes(inst.key)))
               {
                  const BuildTimer timer(budget.ns);
                  StaticBlas sb;
                  sb.vb = inst.key.vb;
                  sb.ib = inst.key.ib;
                  sb.uv_vb = inst.key.uv_vb;
                  sb.norm_vb = inst.key.norm_vb;
                  if (BuildStaticBlas(dev, inst.key, sb))
                  {
                     blas_cache.emplace(inst.key, std::move(sb));
                     budget.blas++;
                     hitch_blas_built.fetch_add(1, std::memory_order_relaxed);
                     tlas_topology_dirty = true;
                     cached_tlas_valid = false;
                  }
                  else if (sb.failed)
                  {
                     budget.blas++;
                     blas_cache.emplace(inst.key, std::move(sb));
                  }
                  else
                  {
                     missing_this_frame++;
                  }
               }
               else
               {
                  missing_this_frame++;
               }
            }
            if (auto ready_it = blas_cache.find(inst.key); ready_it != blas_cache.end() && !ready_it->second.failed && ready_it->second.blas.res)
            {
               ready_it->second.last_seen_frame = frame_counter;
               const uint64_t rkey = BlasKeyHash{}(inst.key) ^ (inst.transform_hash * 0x9E3779B97F4A7C15ull);
               RetainedInstance& slot = room_cache[rkey];
               const bool is_new = (slot.seen_count == 0);
               const uint8_t new_mask = is_new ? inst.instance_mask : uint8_t(slot.instance_mask | inst.instance_mask);
               if (is_new || new_mask != slot.instance_mask)
               {
                  tlas_topology_dirty = true;
                  cached_tlas_valid = false;
               }
               slot.key = inst.key;
               std::memcpy(slot.transform, inst.transform, sizeof(slot.transform));
               // A draw whose texture couldn't be looked up must not replace an albedo that is already known with the neutral default
               if (is_new || inst.has_albedo || (inst.tex_handle != 0 && slot.tex_handle != inst.tex_handle))
               {
                  std::memcpy(slot.meta.albedo, inst.meta.albedo, sizeof(slot.meta.albedo));
                  slot.has_albedo = inst.has_albedo;
               }
               slot.meta.flags = inst.meta.flags;
               if (inst.tex_handle != 0 && slot.tex_handle != inst.tex_handle)
               {
                  slot.tex_handle = inst.tex_handle;
                  cached_tlas_valid = false;
               }
               slot.instance_mask = new_mask;
               if (slot.last_seen_frame != frame_index) slot.seen_count++;
               slot.last_seen_frame = frame_index;
            }
         }
         stat_static_blas = uint32_t(blas_cache.size());
         stat_missing_blas = missing_this_frame;

         // Evict old-floor geometry on scene_changed (even when floors are <25m apart!), transient moving rigid poses (6-frame grace),
         // AND resting rigid objects that vanished strictly inside the camera frustum, while retaining off-screen bays 360 degrees!
         for (auto it = room_cache.begin(); it != room_cache.end();)
         {
            const bool stale_scene = (scene_changed && it->second.last_seen_frame != frame_index);
            const bool transient_moved = (it->second.seen_count <= 2 && frame_index > it->second.last_seen_frame + 6);
            const bool ancient = (room_cache.size() > 1200 && frame_index > it->second.last_seen_frame + 300);
            bool vanished_in_view = false;
            if (!stale_scene && !transient_moved && !ancient && cam_w2p && frame_index > it->second.last_seen_frame + 7)
            {
               auto bit = blas_cache.find(it->second.key);
               if (bit != blas_cache.end() && !bit->second.failed)
                  vanished_in_view = IsInstanceStrictlyInFrustum(bit->second, it->second.transform, cam_pos, cam_w2p);
            }
            if (stale_scene || transient_moved || ancient || vanished_in_view)
            {
               it = room_cache.erase(it);
               tlas_topology_dirty = true;
               cached_tlas_valid = false;
            }
            else ++it;
         }

         // Synchronize static triangle attribute offsets & lazy bindless texture slots across room_cache
         frame_counter++;
         uint32_t cutout_inst_count = 0, no_handle_count = 0, no_tex_count = 0, no_albedo_count = 0;
         for (auto& [rk, ri] : room_cache)
         {
            uint32_t new_off = ri.meta.tri_attr_offset;
            uint32_t new_mflags = ri.meta.mat_flags & ~8u;
            if (auto bit = blas_cache.find(ri.key); bit != blas_cache.end() && !bit->second.failed && bit->second.blas.res)
            {
               new_off = bit->second.tri_attr_offset;
               new_mflags = bit->second.mat_flags;
            }
            const uint32_t new_tex = EnsureBindlessTexture(dev, ri.tex_handle);
            const bool tex_cutout = (new_tex > 0u) && ((new_mflags & 1u) != 0u) && IsTextureAlphaCutout(ri.tex_handle);
            if (tex_cutout) cutout_inst_count++;
            if (ri.tex_handle == 0) no_handle_count++;
            else if (new_tex == 0) no_tex_count++;
            if (!ri.has_albedo && ri.tex_handle != 0)
            {
               ri.has_albedo = GetTextureAlbedo(ri.tex_handle, ri.meta.albedo); // The texture can be captured after the first draw that used it
               if (ri.has_albedo) cached_tlas_valid = false;
            }
            if (!ri.has_albedo) no_albedo_count++;
            const uint32_t final_mflags = new_mflags | (tex_cutout ? 8u : 0u);
            if (ri.meta.tri_attr_offset != new_off || ri.meta.mat_flags != final_mflags)
            {
               const bool cutout_changed = ((ri.meta.mat_flags ^ final_mflags) & 8u) != 0u;
               ri.meta.tri_attr_offset = new_off;
               ri.meta.mat_flags = final_mflags;
               cached_tlas_valid = false;
               if (cutout_changed) tlas_topology_dirty = true;
            }
            if (ri.meta.tex_index != new_tex)
            {
               if (ri.meta.tex_index == 0 && new_tex > 0 && ri.tex_handle != 0)
                  GetTextureAlbedo(ri.tex_handle, ri.meta.albedo);
               ri.meta.tex_index = new_tex;
               cached_tlas_valid = false;
            }
         }
         stat_cutout_inst = cutout_inst_count;
         stat_inst_no_handle = no_handle_count;
         stat_inst_no_tex = no_tex_count;
         stat_inst_no_albedo = no_albedo_count;

         return EmitTLAS(dev, false, !frame_instances.empty());
      }
   };
}
