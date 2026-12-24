#pragma once
#include <intrin.h>
#include <mutex>

// Remembers what the game writes into a few of its constant buffers. Only the start of them, and only of buffers that somebody asked for.
// The game writes on one thread and presents on another, so every function can be called from any thread.
namespace ConstantWatch
{
   constexpr size_t size = 2048; // Up to the end of the bones of characters. The shadow mask pass needs 1232
   struct Entry
   {
      alignas(64) std::byte data[size];
      size_t wanted = 0, known = 0;
      UINT length = 0; // Of the buffer that was asked for
      const void* mapped = nullptr;
      uint64_t used = 0; // When somebody asked for it last
   };

   // Split by address, so that threads hardly ever wait for each other
   constexpr uint32_t shard_count = 16, shard_capacity = 512; // 8192 buffers, 16 MB at most
   struct alignas(64) Shard
   {
      std::mutex mutex;
      std::unordered_map<ID3D11Resource*, Entry> entries;
      uint64_t clock = 0;
   };
   inline Shard shards[shard_count];

   // One bit for each of 65536 hashes: most writes are to buffers that nobody asked for, and are done after looking here.
   // A bit can be set for nothing, but it is never missing for a buffer that has an entry. Every shard has its own part
   constexpr uint32_t filter_words = 65536 / 64 / shard_count;
   inline std::atomic<uint64_t> filter[shard_count][filter_words] = {};

   inline uint32_t Hash(const ID3D11Resource* resource) { return uint32_t((reinterpret_cast<uint64_t>(resource) >> 4) * 0x9E3779B97F4A7C15ull >> 48); }
   inline Shard& GetShard(uint32_t hash) { return shards[hash >> 12]; }
   inline std::atomic<uint64_t>& GetFilter(uint32_t hash) { return filter[hash >> 12][hash >> 6 & (filter_words - 1)]; }
   inline bool MayBeWatched(uint32_t hash) { return GetFilter(hash).load(std::memory_order_acquire) >> (hash & 63) & 1; }

   // Nobody tells when a buffer is gone, and another one can get its address. ReShade doesn't tell how long they are, so reading "wanted" bytes of a shorter one could crash
   inline UINT GetLength(ID3D11Resource* resource)
   {
      D3D11_RESOURCE_DIMENSION dimension;
      resource->GetType(&dimension);
      if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;
      D3D11_BUFFER_DESC desc;
      static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
      return desc.ByteWidth;
   }

   // With the shard locked. Null if nobody asked for it
   inline Entry* Find(Shard& shard, ID3D11Resource* resource, UINT length)
   {
      const auto entry = shard.entries.find(resource);
      if (entry == shard.entries.end()) return nullptr;
      if (entry->second.length == length) return &entry->second;
      shard.entries.erase(entry);
      return nullptr;
   }

   // Drops the quarter that nobody asked for for the longest time: buffers that are gone. With the shard locked
   inline void Evict(Shard& shard)
   {
      std::vector<uint64_t> used;
      used.reserve(shard.entries.size());
      for (const auto& [resource, entry] : shard.entries) used.push_back(entry.used);
      const auto quarter = used.begin() + used.size() / 4;
      std::nth_element(used.begin(), quarter, used.end());
      std::erase_if(shard.entries, [limit = *quarter](const auto& item) { return item.second.used < limit; });

      uint64_t words[filter_words] = {};
      for (const auto& [resource, entry] : shard.entries)
      {
         const uint32_t hash = Hash(resource);
         words[hash >> 6 & (filter_words - 1)] |= 1ull << (hash & 63);
      }
      for (uint32_t i = 0; i < filter_words; i++) filter[&shard - shards][i].store(words[i], std::memory_order_release); // Whole words, so the bits of the ones that stay are always set
   }

   // False until the game wrote the buffer for the first time after it was asked for
   inline bool Get(ID3D11Buffer* buffer, size_t bytes, void* data)
   {
      if (!buffer || bytes > size) return false;
      const UINT length = GetLength(buffer);
      if (length < bytes) return false;
      const uint32_t hash = Hash(buffer);
      Shard& shard = GetShard(hash);
      const std::lock_guard lock(shard.mutex);
      auto found = shard.entries.find(buffer);
      if (found == shard.entries.end())
      {
         if (shard.entries.size() >= shard_capacity) Evict(shard);
         found = shard.entries.try_emplace(buffer).first;
         GetFilter(hash).fetch_or(1ull << (hash & 63), std::memory_order_release);
      }
      Entry& entry = found->second;
      entry.used = ++shard.clock;
      if (entry.length != length)
      {
         entry.wanted = entry.known = 0;
         entry.mapped = nullptr;
         entry.length = length;
      }
      entry.wanted = (std::max)(entry.wanted, bytes);
      if (entry.known < bytes) return false;
      std::memcpy(data, entry.data, bytes);
      return true;
   }

   inline void OnUpdate(ID3D11Resource* resource, const void* data, uint64_t offset, uint64_t bytes)
   {
      const uint32_t hash = Hash(resource);
      if (!data || !MayBeWatched(hash)) return;
      const UINT length = GetLength(resource);
      Shard& shard = GetShard(hash);
      const std::lock_guard lock(shard.mutex);
      Entry* const entry = Find(shard, resource, length);
      if (!entry) return;
      const bool complete = offset == 0 && bytes >= entry->wanted;
      if (complete) std::memcpy(entry->data, data, entry->wanted);
      entry->known = complete ? entry->wanted : 0;
   }

   inline void OnMap(ID3D11Resource* resource, uint64_t offset, uint64_t bytes, bool discard, void* data)
   {
      const uint32_t hash = Hash(resource);
      if (!MayBeWatched(hash)) return;
      const UINT length = GetLength(resource);
      Shard& shard = GetShard(hash);
      const std::lock_guard lock(shard.mutex);
      Entry* const entry = Find(shard, resource, length);
      if (!entry) return;
      entry->known = 0;
      entry->mapped = discard && offset == 0 && bytes >= entry->wanted ? data : nullptr;
   }

   // Right before the memory goes back to the driver. It is slow to read, except with these instructions
   inline void OnUnmap(ID3D11Resource* resource)
   {
      const uint32_t hash = Hash(resource);
      if (!MayBeWatched(hash)) return;
      Shard& shard = GetShard(hash);
      const std::lock_guard lock(shard.mutex);
      const auto found = shard.entries.find(resource); // "OnMap" looked at the length
      if (found == shard.entries.end() || !found->second.mapped) return;
      Entry& entry = found->second;
      auto* source = static_cast<std::byte*>(const_cast<void*>(entry.mapped));
      entry.mapped = nullptr;
      const size_t wanted = (std::min)(entry.wanted, size_t(entry.length));
      if (reinterpret_cast<uintptr_t>(source) % 16 == 0)
      {
         for (size_t i = 0; i < wanted; i += 16) _mm_store_si128(reinterpret_cast<__m128i*>(entry.data + i), _mm_stream_load_si128(reinterpret_cast<__m128i*>(source + i)));
      }
      else std::memcpy(entry.data, source, wanted);
      entry.known = wanted;
   }

   inline void OnMapEvent(reshade::api::device*, reshade::api::resource resource, uint64_t offset, uint64_t bytes, reshade::api::map_access access, void** data)
   {
      if (data) OnMap(reinterpret_cast<ID3D11Resource*>(resource.handle), offset, bytes, access == reshade::api::map_access::write_discard, *data);
   }
   inline void OnUnmapEvent(reshade::api::device*, reshade::api::resource resource) { OnUnmap(reinterpret_cast<ID3D11Resource*>(resource.handle)); }
   inline bool OnUpdateEvent(reshade::api::device*, const void* data, reshade::api::resource resource, uint64_t offset, uint64_t bytes)
   {
      OnUpdate(reinterpret_cast<ID3D11Resource*>(resource.handle), data, offset, bytes);
      return false;
   }
   inline bool OnUpdateCommandEvent(reshade::api::command_list*, const void* data, reshade::api::resource resource, uint64_t offset, uint64_t bytes)
   {
      OnUpdate(reinterpret_cast<ID3D11Resource*>(resource.handle), data, offset, bytes);
      return false;
   }

   inline void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapEvent);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapEvent);
      reshade::register_event<reshade::addon_event::update_buffer_region>(OnUpdateEvent);
      reshade::register_event<reshade::addon_event::update_buffer_region_command>(OnUpdateCommandEvent);
   }

   inline void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapEvent);
      reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapEvent);
      reshade::unregister_event<reshade::addon_event::update_buffer_region>(OnUpdateEvent);
      reshade::unregister_event<reshade::addon_event::update_buffer_region_command>(OnUpdateCommandEvent);
   }
}
