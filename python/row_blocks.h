// python/row_blocks.h

#pragma once

#include <pybind11/numpy.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#endif

// See bindings_common.h on why these headers use an unnamed namespace.
namespace
{

// Rows collected while a tape is read, handed over as one numpy array.
//
// The rows sit in blocks, and toArray() frees each block as soon as it is
// copied, so they are in memory about once. A vector holds them twice while it
// grows, and once more next to the array they are copied into.
template <typename T>
class RowBlocks
{
  static_assert(std::is_trivially_copyable_v<T>);
  static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);

 public:
  void push_back(const T& row)
  {
    if (_blocks.empty() || _blocks.back().used == _blocks.back().capacity)
    {
      addBlock();
    }
    auto& block = _blocks.back();
    block.rows[block.used++] = row;
    ++_size;
  }

  size_t size() const noexcept { return _size; }

  // Leaves the collection empty. Needs the GIL.
  pybind11::array_t<T> toArray()
  {
    pybind11::array_t<T> out(static_cast<pybind11::ssize_t>(_size));
    T* dst = out.mutable_data();
    for (auto& block : _blocks)
    {
      std::memcpy(dst, block.rows.get(), block.used * sizeof(T));
      dst += block.used;
      block.rows.reset();
    }
    _blocks.clear();
    _size = 0;
    return out;
  }

 private:
  static constexpr size_t kMinRows = std::max<size_t>(1, 4096 / sizeof(T));
  static constexpr size_t kMaxRows = std::max<size_t>(kMinRows, (size_t{1} << 20) / sizeof(T));

  // A full-size block comes from the kernel on Linux and goes back to it when it
  // is freed. glibc takes blocks of this size from its heap as soon as the
  // process has freed a larger one, and the heap keeps what is freed inside it.
  struct Release
  {
    bool mapped{false};

    void operator()(T* rows) const noexcept
    {
#ifdef __linux__
      if (mapped)
      {
        ::munmap(rows, kMaxRows * sizeof(T));
        return;
      }
#endif
      ::operator delete(rows);
    }
  };

  using Rows = std::unique_ptr<T[], Release>;

  struct Block
  {
    Rows rows;
    size_t used;
    size_t capacity;
  };

  static Rows allocate(size_t capacity)
  {
#ifdef __linux__
    if (capacity == kMaxRows)
    {
      void* rows = ::mmap(nullptr, kMaxRows * sizeof(T), PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (rows == MAP_FAILED)
      {
        throw std::bad_alloc();
      }
      return Rows(static_cast<T*>(rows), Release{true});
    }
#endif
    return Rows(static_cast<T*>(::operator new(capacity * sizeof(T))));
  }

  // Blocks double up to 1 MiB: a read of a few rows takes a small one.
  void addBlock()
  {
    const size_t capacity = std::clamp(_size, kMinRows, kMaxRows);
    _blocks.push_back({allocate(capacity), 0, capacity});
  }

  std::vector<Block> _blocks;
  size_t _size{0};
};

}  // namespace
