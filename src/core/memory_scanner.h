// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Error;

class MemoryScan
{
public:
  enum class Operator
  {
    Any,
    LessThanLast,
    LessEqualLast,
    GreaterThanLast,
    GreaterEqualLast,
    NotEqualLast,
    EqualLast,
    DecreasedBy,
    IncreasedBy,
    ChangedBy,
    Equal,
    NotEqual,
    LessThan,
    LessEqual,
    GreaterThan,
    GreaterEqual
  };

  struct Result
  {
    PhysicalMemoryAddress address;
    u32 value;
    u32 last_value;
    u32 first_value;
    bool value_changed;

    bool Filter(Operator op, u32 comp_value, bool is_signed) const;
    void UpdateValue(MemoryAccessSize size, bool is_signed);
  };

  using ResultVector = std::vector<Result>;

  MemoryScan();
  ~MemoryScan();

  u32 GetValue() const { return m_value; }
  bool GetValueSigned() const { return m_signed; }
  MemoryAccessSize GetSize() const { return m_size; }
  Operator GetOperator() const { return m_operator; }
  PhysicalMemoryAddress GetStartAddress() const { return m_start_address; }
  PhysicalMemoryAddress GetEndAddress() const { return m_end_address; }
  const ResultVector& GetResults() const { return m_results; }
  const Result& GetResult(u32 index) const { return m_results[index]; }
  u32 GetResultCount() const { return static_cast<u32>(m_results.size()); }

  void SetValue(u32 value) { m_value = value; }
  void SetValueSigned(bool s) { m_signed = s; }
  void SetSize(MemoryAccessSize size) { m_size = size; }
  void SetOperator(Operator op) { m_operator = op; }
  void SetStartAddress(PhysicalMemoryAddress addr) { m_start_address = addr; }
  void SetEndAddress(PhysicalMemoryAddress addr) { m_end_address = addr; }

  void ResetSearch();
  void Search();
  void SearchAgain();
  void UpdateResultsValues();

  void SetResultValue(u32 index, u32 value);
  /// Drop a result row (e.g. user-removed). Same effect as if it failed the next filter pass.
  void RemoveResult(u32 index);

private:
  void SearchBytes();
  void SearchHalfwords();
  void SearchWords();

  u32 m_value = 0;
  MemoryAccessSize m_size = MemoryAccessSize::HalfWord;
  Operator m_operator = Operator::Any;
  PhysicalMemoryAddress m_start_address = 0;
  PhysicalMemoryAddress m_end_address = 0x200000;
  ResultVector m_results;
  bool m_signed = false;
};

class MemoryWatchList
{
public:
  MemoryWatchList();
  MemoryWatchList(const MemoryWatchList&) = delete;
  MemoryWatchList& operator=(const MemoryWatchList&) = delete;
  MemoryWatchList(MemoryWatchList&&) = delete;
  MemoryWatchList& operator=(MemoryWatchList&&) = delete;
  ~MemoryWatchList();

  enum class DisplayType : u8
  {
    Hex,
    Signed,
    Unsigned,
    Binary,
    Float,
    Fixed12_4,
    Fixed20_12,
    Fixed16_16
  };

  enum class PreviousValueMode : u8
  {
    LastFrame,
    LastChange,
    Original
  };

  struct Entry
  {
    std::string description;
    u32 address = 0;
    u32 value = 0;
    u32 previous_value = 0;
    u32 original_value = 0;
    MemoryAccessSize size = MemoryAccessSize::Byte;
    bool is_signed = false;
    DisplayType display_type = DisplayType::Hex;
    bool freeze = false;
    bool changed = false;
    bool big_endian = false;
    u32 change_count = 0;
  };

  using EntryVector = std::vector<Entry>;

  std::optional<Entry> GetEntryByAddress(u32 address) const;
  EntryVector GetEntries() const;
  Entry GetEntry(u32 index) const;
  u32 GetEntryCount() const;
  bool HasEntriesChanged() const;

  /// Registers this list so frozen addresses are re-applied every emulated frame (core thread).
  void RegisterForFrameEndFreezeWrites();
  void UnregisterForFrameEndFreezeWrites();

  static void ApplyFrameEndFreezeWritesForAllLists();

  /// True if any registered freeze list has an active frozen entry overlapping this byte range (by physical RAM
  /// offset after virtual-to-physical masking). Used so RAM Search / RAM Watch / hex editor can show a unified
  /// freeze highlight across tools.
  static bool IsAnyRegisteredFrozenMemoryTouchingAddressRange(u32 address, MemoryAccessSize size);

  struct FrozenPhysicalRange
  {
    PhysicalMemoryAddress start = 0;
    u32 byte_length = 0;
  };

  /// Appends one range per frozen entry in registered lists (may overlap).
  static void CollectRegisteredFrozenPhysicalRanges(std::vector<FrozenPhysicalRange>* out);

  static bool HasAnyRegisteredFrozenEntry();
  static void UpdateRegisteredFrozenMemoryAfterPoke(u32 address, u32 byte_length);

  bool AddEntry(std::string description, u32 address, MemoryAccessSize size, bool is_signed, bool freeze,
                DisplayType display_type = DisplayType::Hex, bool allow_duplicate_address = false,
                bool no_memory_update = false, bool big_endian = false);
  bool AddEntry(Entry entry, bool allow_duplicate_address = false, bool no_memory_update = true);
  bool GetEntryFreeze(u32 index) const;

  void RemoveEntry(u32 index);
  bool RemoveEntryByDescription(const char* description);
  bool RemoveEntryByAddress(u32 address);

  void SetEntryDescription(u32 index, std::string description);
  void SetEntryFreeze(u32 index, bool freeze);
  void SetEntryValue(u32 index, u32 value);

  void UpdateValues(PreviousValueMode previous_value_mode = PreviousValueMode::LastFrame);
  /// Reads the live value at the entry's address (honors big-endian display), without updating the list.
  bool ReadCurrentMemoryValue(u32 index, u32* out_value) const;
  void ResetPreviousValues(PreviousValueMode previous_value_mode);
  void ClearChangeCounts();
  void SetEntries(EntryVector entries, bool entries_changed = true);

  void ClearEntries();

  bool LoadFromFile(const char* path, Error* error);
  bool SaveToFile(const char* path, Error* error);

private:
  void ApplyFrameEndFreezeWrites();
  void UpdateFrozenEntriesFromMemoryForPhysicalRange(PhysicalMemoryAddress base, u64 range_end);
  static void SetEntryValue(Entry* entry, u32 value);
  static void UpdateEntryValue(Entry* entry);

  mutable std::recursive_mutex m_mutex;
  EntryVector m_entries;
  bool m_entries_changed = false;
  bool m_frame_end_registered = false;
};
