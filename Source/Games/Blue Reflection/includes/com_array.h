#pragma once

#include <new>

// An array of "com_ptr", for code that runs for every draw of the game. The compiler sets up and clears an ordinary one with a function call per element, used or not.
// This one only releases entries that hold a pointer, without violating strict aliasing.
template <typename T, size_t N>
struct com_array
{
   static_assert(sizeof(com_ptr<T>) == sizeof(T*));

   com_array()
   {
      for (size_t i = 0; i < N; i++) ::new (&slots[i].ptr) com_ptr<T>();
   }
   ~com_array()
   {
      for (size_t i = 0; i < N; i++)
         if (slots[i].ptr) slots[i].ptr.reset();
   }
   com_array(const com_array&) = delete;
   com_array& operator=(const com_array&) = delete;

   com_ptr<T>& operator[](size_t i) { return slots[i].ptr; }
   const com_ptr<T>& operator[](size_t i) const { return slots[i].ptr; }
   static constexpr size_t size() { return N; }

private:
   union Slot
   {
      T* raw;
      com_ptr<T> ptr;
      Slot() : raw(nullptr) {}
      ~Slot() {}
   };
   Slot slots[N];
};
