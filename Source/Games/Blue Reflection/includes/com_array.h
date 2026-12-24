#pragma once

#include <cstring>

// An array of "com_ptr", for code that runs for every draw of the game. The compiler sets up and clears an ordinary one with a function call per element, used or not.
// This one is only cleared where something is in it. That saved 0.4 ms per frame in the classroom, where the processor is the limit.
template <typename T, size_t N>
struct com_array
{
   static_assert(sizeof(com_ptr<T>) == sizeof(T*));

   com_array() { std::memset(pointers, 0, sizeof(pointers)); }
   ~com_array()
   {
      for (T* const pointer : pointers)
         if (pointer) pointer->Release();
   }
   com_array(const com_array&) = delete;
   com_array& operator=(const com_array&) = delete;

   com_ptr<T>& operator[](size_t i) { return reinterpret_cast<com_ptr<T>*>(pointers)[i]; }
   const com_ptr<T>& operator[](size_t i) const { return reinterpret_cast<const com_ptr<T>*>(pointers)[i]; }
   static constexpr size_t size() { return N; }

private:
   T* pointers[N];
};
