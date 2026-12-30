/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lrvx
{

// Values by a 64-bit id, for a set whose members come and go while its size
// stays about the same, like the orders that work right now. An insert takes
// the place the last erase gave back, so a set that does not grow takes no
// memory. A value stays where it is until its id is erased; clear() keeps the
// memory.
//
// The ids are in an open-addressing table: linear probing, no tombstones, never
// more than half full. Any id is allowed, 0 included.
template <typename Value>
class IdMap
{
 public:
  IdMap() = default;
  // The values stay where they are, and `other` is empty and can be used again.
  IdMap(IdMap&& other) noexcept
      : _slots(std::move(other._slots)),
        _chunks(std::move(other._chunks)),
        _free(std::move(other._free)),
        _size(std::exchange(other._size, 0)),
        _shift(other._shift)
  {
  }

  size_t size() const noexcept { return _size; }
  bool empty() const noexcept { return _size == 0; }

  Value* find(uint64_t id) noexcept
  {
    const size_t at = locate(id);
    return at == kNone ? nullptr : &value(_slots[at].place);
  }
  const Value* find(uint64_t id) const noexcept { return const_cast<IdMap*>(this)->find(id); }
  bool contains(uint64_t id) const noexcept { return locate(id) != kNone; }
  // Throws std::out_of_range when the id is not there.
  const Value& at(uint64_t id) const
  {
    const Value* const found = find(id);
    if (found == nullptr)
    {
      throw std::out_of_range("IdMap::at: no such id");
    }
    return *found;
  }

  Value& operator[](uint64_t id) { return *insert(id).first; }

  // The value of the id, and whether the id is new. A new one has Value{}.
  std::pair<Value*, bool> insert(uint64_t id)
  {
    if (_slots.empty())
    {
      grow();
    }
    const size_t mask = _slots.size() - 1;
    size_t at = home(id);
    for (; _slots[at].place != 0; at = (at + 1) & mask)
    {
      if (_slots[at].id == id)
      {
        return {&value(_slots[at].place), false};
      }
    }
    if (2 * (_size + 1) > _slots.size())
    {
      grow();
      at = gapFor(id);
    }
    const uint32_t place = takePlace();
    _slots[at] = {.id = id, .place = place};
    ++_size;
    return {&value(place), true};
  }

  bool erase(uint64_t id)
  {
    const size_t at = locate(id);
    if (at == kNone)
    {
      return false;
    }
    const uint32_t place = _slots[at].place;
    unlink(at);
    value(place) = Value{};
    _free.push_back(place);
    return true;
  }

  // The value of `from` becomes the value of `to`; the one `to` had is gone.
  void rename(uint64_t from, uint64_t to)
  {
    const size_t at = locate(from);
    if (at == kNone || from == to)
    {
      return;
    }
    const uint32_t place = _slots[at].place;
    erase(to);
    unlink(locate(from));
    _slots[gapFor(to)] = {.id = to, .place = place};
    ++_size;
  }

  void clear()
  {
    for (Slot& slot : _slots)
    {
      if (slot.place != 0)
      {
        value(slot.place) = Value{};
        _free.push_back(slot.place);
        slot = {};
      }
    }
    _size = 0;
  }

 private:
  struct Slot
  {
    uint64_t id{0};
    uint32_t place{0};  // 0: nothing here
  };
  static constexpr size_t kNone = ~size_t{0};
  static constexpr size_t kChunk = 16;

  size_t home(uint64_t id) const noexcept
  {
    // Ids given out in a row land far from each other.
    return static_cast<size_t>((id * 0x9E3779B97F4A7C15ull) >> _shift);
  }

  size_t locate(uint64_t id) const noexcept
  {
    if (_size == 0)
    {
      return kNone;
    }
    const size_t mask = _slots.size() - 1;
    for (size_t at = home(id); _slots[at].place != 0; at = (at + 1) & mask)
    {
      if (_slots[at].id == id)
      {
        return at;
      }
    }
    return kNone;
  }

  // Where an id that is not in the table goes.
  size_t gapFor(uint64_t id) const noexcept
  {
    const size_t mask = _slots.size() - 1;
    size_t at = home(id);
    while (_slots[at].place != 0)
    {
      at = (at + 1) & mask;
    }
    return at;
  }

  // Closes the gap: an entry the gap would cut off from its home moves into it.
  void unlink(size_t gap) noexcept
  {
    const size_t mask = _slots.size() - 1;
    for (size_t at = (gap + 1) & mask; _slots[at].place != 0; at = (at + 1) & mask)
    {
      if (((at - home(_slots[at].id)) & mask) >= ((at - gap) & mask))
      {
        _slots[gap] = _slots[at];
        gap = at;
      }
    }
    _slots[gap] = {};
    --_size;
  }

  Value& value(uint32_t place) const noexcept
  {
    return _chunks[(place - 1) / kChunk][(place - 1) % kChunk];
  }

  uint32_t takePlace()
  {
    if (_free.empty())
    {
      _free.reserve((_chunks.size() + 1) * kChunk);
      _chunks.push_back(std::make_unique<Value[]>(kChunk));
      const uint32_t last = static_cast<uint32_t>(_chunks.size() * kChunk);
      for (uint32_t i = 0; i < kChunk; ++i)
      {
        _free.push_back(last - i);
      }
    }
    const uint32_t place = _free.back();
    _free.pop_back();
    return place;
  }

  void grow()
  {
    std::vector<Slot> old(_slots.empty() ? 16 : 2 * _slots.size());
    old.swap(_slots);
    _shift = 64 - std::countr_zero(_slots.size());
    for (const Slot& slot : old)
    {
      if (slot.place != 0)
      {
        _slots[gapFor(slot.id)] = slot;
      }
    }
  }

  std::vector<Slot> _slots;
  std::vector<std::unique_ptr<Value[]>> _chunks;
  std::vector<uint32_t> _free;
  size_t _size{0};
  int _shift{63};
};

}  // namespace lrvx
