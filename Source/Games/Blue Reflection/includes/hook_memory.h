#pragma once

// Every hook into the game's code needs a bit of memory within 2 GB of it. The game's own memory pools take that whole range while it starts: usually 2 MB are left, sometimes nothing in one piece.
// Then all hooks after the first frames failed, and the camera features and the particle fix were gone until the next start. So this takes 64 KB as soon as the mod is loaded. SafetyHook places everything in there.
namespace HookMemory
{
   inline bool Reserve()
   {
      static bool success = false;
      if (success) return true;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"BLUE_REFLECTION.exe"));
      if (!base) return false;
      static const std::shared_ptr<safetyhook::Allocator> allocator = safetyhook::Allocator::global();
      auto allocation = allocator->allocate_near({ base }, 16, 0x7F000000); // The range counts from the hook, so this stays a bit closer
      if (!allocation) return false;
      static safetyhook::Allocation* const keep = new safetyhook::Allocation(std::move(*allocation)); // The library gives back the 64 KB with the last allocation in there. Never deleted, the hooks are never removed either
      return success = keep != nullptr;
   }
}
