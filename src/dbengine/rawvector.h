// Copyright (c) 2020 Ivan K.
// Copyright (c) 2020 The BCNode developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

// A vector whose resize() leaves new elements as the memory had them: for an array that is
// assigned whole before it is read. Value-initializing it first is a serial pass over the whole
// array and, on fresh memory, a page fault per page in the one thread that sizes it.
// Plain records only
template<typename T>
struct CNoInitAllocator : std::allocator<T> {
  template<typename U> struct rebind { using other = CNoInitAllocator<U>; };
  CNoInitAllocator() = default;
  template<typename U> CNoInitAllocator(const CNoInitAllocator<U>&) {}
  template<typename U> void construct(U*) noexcept { static_assert(std::is_trivially_destructible_v<U> && std::is_standard_layout_v<U>); }
  template<typename U, typename... Args> void construct(U *p, Args&&... args) { ::new(static_cast<void*>(p)) U(std::forward<Args>(args)...); }
};
template<typename T> using CScratchVector = std::vector<T, CNoInitAllocator<T>>;
