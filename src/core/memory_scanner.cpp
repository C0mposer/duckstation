// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "memory_scanner.h"
#include "bus.h"
#include "cpu_core.h"
#include "cpu_core_private.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/ryml_helpers.h"
#include "common/string_util.h"

#include "fmt/format.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <limits>

LOG_CHANNEL(Cheats);

namespace {
static std::mutex s_memory_watch_frame_end_registry_mutex;
static std::vector<MemoryWatchList*> s_memory_watch_frame_end_lists;
static constexpr char kSeparatorPrefix[] = "[separator] ";
static constexpr char kLegacyRAMDomain[] = "RAM";
static constexpr char kLegacyScratchpadDomain[] = "Scratchpad";
} // namespace

static bool IsSeparatorRowDescription(const std::string& description)
{
  return description.rfind(kSeparatorPrefix, 0) == 0;
}

static std::string_view GetSeparatorRowText(const std::string& description)
{
  if (!IsSeparatorRowDescription(description))
    return std::string_view(description);

  return std::string_view(description).substr(std::size(kSeparatorPrefix) - 1);
}

static constexpr u32 GetValueMaskForSize(const MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return UINT32_C(0x000000FF);

    case MemoryAccessSize::HalfWord:
      return UINT32_C(0x0000FFFF);

    case MemoryAccessSize::Word:
    default:
      return std::numeric_limits<u32>::max();
  }
}

static u32 MaskValueForSize(const u32 value, const MemoryAccessSize size)
{
  return (value & GetValueMaskForSize(size));
}

static u32 MemoryAccessSizeToByteCount(MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return 1;

    case MemoryAccessSize::HalfWord:
      return 2;

    case MemoryAccessSize::Word:
    default:
      return 4;
  }
}

static u32 SwapValueForEndianness(const u32 value, const MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return MaskValueForSize(value, size);

    case MemoryAccessSize::HalfWord:
      return ZeroExtend32(ByteSwap(Truncate16(value)));

    case MemoryAccessSize::Word:
    default:
      return ByteSwap(value);
  }
}

static bool ReadEntryMemoryValue(const MemoryWatchList::Entry& entry, u32* value)
{
  u32 raw_value = 0;
  switch (entry.size)
  {
    case MemoryAccessSize::Byte:
    {
      u8 bvalue = 0;
      if (!CPU::SafeReadMemoryByte(entry.address, &bvalue))
        return false;

      raw_value = ZeroExtend32(bvalue);
    }
    break;

    case MemoryAccessSize::HalfWord:
    {
      u16 hvalue = 0;
      if (!CPU::SafeReadMemoryHalfWord(entry.address, &hvalue))
        return false;

      raw_value = ZeroExtend32(hvalue);
    }
    break;

    case MemoryAccessSize::Word:
    {
      if (!CPU::SafeReadMemoryWord(entry.address, &raw_value))
        return false;
    }
    break;
  }

  raw_value = MaskValueForSize(raw_value, entry.size);
  if (entry.big_endian)
    raw_value = SwapValueForEndianness(raw_value, entry.size);

  *value = MaskValueForSize(raw_value, entry.size);
  return true;
}

static std::optional<MemoryAccessSize> ParseLegacySizeChar(const char ch)
{
  switch (ch)
  {
    case 'b':
      return MemoryAccessSize::Byte;

    case 'w':
      return MemoryAccessSize::HalfWord;

    case 'd':
      return MemoryAccessSize::Word;

    default:
      return std::nullopt;
  }
}

static char GetLegacySizeChar(const MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return 'b';

    case MemoryAccessSize::HalfWord:
      return 'w';

    case MemoryAccessSize::Word:
    default:
      return 'd';
  }
}

static std::optional<MemoryWatchList::DisplayType> ParseLegacyDisplayTypeChar(const char ch)
{
  switch (ch)
  {
    case 'h':
      return MemoryWatchList::DisplayType::Hex;

    case 's':
      return MemoryWatchList::DisplayType::Signed;

    case 'u':
      return MemoryWatchList::DisplayType::Unsigned;

    case 'b':
      return MemoryWatchList::DisplayType::Binary;

    case 'f':
      return MemoryWatchList::DisplayType::Float;

    case '1':
      return MemoryWatchList::DisplayType::Fixed12_4;

    case '2':
      return MemoryWatchList::DisplayType::Fixed20_12;

    case '3':
      return MemoryWatchList::DisplayType::Fixed16_16;

    default:
      return std::nullopt;
  }
}

static char GetLegacyDisplayTypeChar(const MemoryWatchList::DisplayType display_type)
{
  switch (display_type)
  {
    case MemoryWatchList::DisplayType::Hex:
      return 'h';

    case MemoryWatchList::DisplayType::Signed:
      return 's';

    case MemoryWatchList::DisplayType::Unsigned:
      return 'u';

    case MemoryWatchList::DisplayType::Binary:
      return 'b';

    case MemoryWatchList::DisplayType::Float:
      return 'f';

    case MemoryWatchList::DisplayType::Fixed12_4:
      return '1';

    case MemoryWatchList::DisplayType::Fixed20_12:
      return '2';

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      return '3';
  }
}

static bool IsScratchpadAddress(const VirtualMemoryAddress address)
{
  return ((address & CPU::SCRATCHPAD_ADDR_MASK) == CPU::SCRATCHPAD_ADDR &&
          (address & CPU::SCRATCHPAD_OFFSET_MASK) < CPU::SCRATCHPAD_SIZE);
}

static std::string_view GetLegacyDomainNameForAddress(const VirtualMemoryAddress address)
{
  return IsScratchpadAddress(address) ? std::string_view(kLegacyScratchpadDomain) : std::string_view(kLegacyRAMDomain);
}

static u32 GetLegacyDomainAddress(const VirtualMemoryAddress address)
{
  if (IsScratchpadAddress(address))
    return (address & CPU::SCRATCHPAD_OFFSET_MASK);

  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  if (phys_address < Bus::RAM_MIRROR_END)
    return phys_address;

  return address;
}

static u32 ResolveLegacyDomainAddress(const std::string_view domain_name, const u32 address)
{
  if (StringUtil::ContainsNoCase(domain_name, "scratch"))
    return (CPU::SCRATCHPAD_ADDR | (address & CPU::SCRATCHPAD_OFFSET_MASK));

  return address;
}

static bool IsValidScanAddress(VirtualMemoryAddress address)
{
  if ((address & CPU::SCRATCHPAD_ADDR_MASK) == CPU::SCRATCHPAD_ADDR &&
      (address & CPU::SCRATCHPAD_OFFSET_MASK) < CPU::SCRATCHPAD_SIZE)
  {
    return true;
  }

  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  if (phys_address < Bus::RAM_MIRROR_END)
    return true;

  if (phys_address >= Bus::BIOS_BASE && phys_address < (Bus::BIOS_BASE + Bus::BIOS_SIZE))
    return true;

  return false;
}

MemoryScan::MemoryScan() = default;

MemoryScan::~MemoryScan() = default;

void MemoryScan::ResetSearch()
{
  m_results.clear();
}

void MemoryScan::Search()
{
  m_results.clear();

  switch (m_size)
  {
    case MemoryAccessSize::Byte:
      SearchBytes();
      break;

    case MemoryAccessSize::HalfWord:
      SearchHalfwords();
      break;

    case MemoryAccessSize::Word:
      SearchWords();
      break;

    default:
      break;
  }
}

void MemoryScan::SearchBytes()
{
  for (PhysicalMemoryAddress address = m_start_address; address < m_end_address; address++)
  {
    if (!IsValidScanAddress(address))
      continue;

    u8 bvalue = 0;
    if (!CPU::SafeReadMemoryByte(address, &bvalue)) [[unlikely]]
      continue;

    Result res;
    res.address = address;
    res.value = m_signed ? SignExtend32(bvalue) : ZeroExtend32(bvalue);
    res.last_value = res.value;
    res.first_value = res.value;
    res.value_changed = false;

    if (res.Filter(m_operator, m_value, m_signed))
      m_results.push_back(res);
  }
}

void MemoryScan::SearchHalfwords()
{
  for (PhysicalMemoryAddress address = m_start_address; address < m_end_address; address += 2)
  {
    if (!IsValidScanAddress(address))
      continue;

    u16 bvalue = 0;
    if (!CPU::SafeReadMemoryHalfWord(address, &bvalue)) [[unlikely]]
      continue;

    Result res;
    res.address = address;
    res.value = m_signed ? SignExtend32(bvalue) : ZeroExtend32(bvalue);
    res.last_value = res.value;
    res.first_value = res.value;
    res.value_changed = false;

    if (res.Filter(m_operator, m_value, m_signed))
      m_results.push_back(res);
  }
}

void MemoryScan::SearchWords()
{
  for (PhysicalMemoryAddress address = m_start_address; address < m_end_address; address += 4)
  {
    if (!IsValidScanAddress(address))
      continue;

    u32 bvalue = 0;
    if (!CPU::SafeReadMemoryWord(address, &bvalue)) [[unlikely]]
      continue;

    Result res;
    res.address = address;
    res.value = bvalue;
    res.last_value = res.value;
    res.first_value = res.value;
    res.value_changed = false;

    if (res.Filter(m_operator, m_value, m_signed))
      m_results.push_back(res);
  }
}

void MemoryScan::SearchAgain()
{
  ResultVector new_results;
  new_results.reserve(m_results.size());
  for (Result& res : m_results)
  {
    res.UpdateValue(m_size, m_signed);

    if (res.Filter(m_operator, m_value, m_signed))
    {
      res.last_value = res.value;
      new_results.push_back(res);
    }
  }

  m_results.swap(new_results);
}

void MemoryScan::UpdateResultsValues()
{
  for (Result& res : m_results)
    res.UpdateValue(m_size, m_signed);
}

void MemoryScan::RemoveResult(u32 index)
{
  if (index >= m_results.size())
    return;

  m_results.erase(m_results.begin() + static_cast<size_t>(index));
}

void MemoryScan::SetResultValue(u32 index, u32 value)
{
  if (index >= m_results.size())
    return;

  Result& res = m_results[index];
  if (res.value == value)
    return;

  switch (m_size)
  {
    case MemoryAccessSize::Byte:
      CPU::SafeWriteMemoryByte(res.address, Truncate8(value));
      break;

    case MemoryAccessSize::HalfWord:
      CPU::SafeWriteMemoryHalfWord(res.address, Truncate16(value));
      break;

    case MemoryAccessSize::Word:
      CPU::SafeWriteMemoryWord(res.address, value);
      break;
  }

  MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(res.address, MemoryAccessSizeToByteCount(m_size));
  res.value = value;
  res.value_changed = true;
}

bool MemoryScan::Result::Filter(Operator op, u32 comp_value, bool is_signed) const
{
  switch (op)
  {
    case Operator::Equal:
    {
      return (value == comp_value);
    }

    case Operator::NotEqual:
    {
      return (value != comp_value);
    }

    case Operator::GreaterThan:
    {
      return is_signed ? (static_cast<s32>(value) > static_cast<s32>(comp_value)) : (value > comp_value);
    }

    case Operator::GreaterEqual:
    {
      return is_signed ? (static_cast<s32>(value) >= static_cast<s32>(comp_value)) : (value >= comp_value);
    }

    case Operator::LessThan:
    {
      return is_signed ? (static_cast<s32>(value) < static_cast<s32>(comp_value)) : (value < comp_value);
    }

    case Operator::LessEqual:
    {
      return is_signed ? (static_cast<s32>(value) <= static_cast<s32>(comp_value)) : (value <= comp_value);
    }

    case Operator::IncreasedBy:
    {
      return is_signed ? ((static_cast<s32>(value) - static_cast<s32>(last_value)) == static_cast<s32>(comp_value)) :
                         ((value - last_value) == comp_value);
    }

    case Operator::DecreasedBy:
    {
      return is_signed ? ((static_cast<s32>(last_value) - static_cast<s32>(value)) == static_cast<s32>(comp_value)) :
                         ((last_value - value) == comp_value);
    }

    case Operator::ChangedBy:
    {
      if (is_signed)
        return (std::abs(static_cast<s32>(last_value) - static_cast<s32>(value)) == static_cast<s32>(comp_value));
      else
        return ((last_value > value) ? (last_value - value) : (value - last_value)) == comp_value;
    }

    case Operator::EqualLast:
    {
      return (value == last_value);
    }

    case Operator::NotEqualLast:
    {
      return (value != last_value);
    }

    case Operator::GreaterThanLast:
    {
      return is_signed ? (static_cast<s32>(value) > static_cast<s32>(last_value)) : (value > last_value);
    }

    case Operator::GreaterEqualLast:
    {
      return is_signed ? (static_cast<s32>(value) >= static_cast<s32>(last_value)) : (value >= last_value);
    }

    case Operator::LessThanLast:
    {
      return is_signed ? (static_cast<s32>(value) < static_cast<s32>(last_value)) : (value < last_value);
    }

    case Operator::LessEqualLast:
    {
      return is_signed ? (static_cast<s32>(value) <= static_cast<s32>(last_value)) : (value <= last_value);
    }

    case Operator::Any:
      return true;

    default:
      return false;
  }
}

void MemoryScan::Result::UpdateValue(MemoryAccessSize size, bool is_signed)
{
  const u32 old_value = value;

  switch (size)
  {
    case MemoryAccessSize::Byte:
    {
      u8 bvalue = 0;
      if (CPU::SafeReadMemoryByte(address, &bvalue)) [[likely]]
        value = is_signed ? SignExtend32(bvalue) : ZeroExtend32(bvalue);
    }
    break;

    case MemoryAccessSize::HalfWord:
    {
      u16 bvalue = 0;
      if (CPU::SafeReadMemoryHalfWord(address, &bvalue)) [[likely]]
        value = is_signed ? SignExtend32(bvalue) : ZeroExtend32(bvalue);
    }
    break;

    case MemoryAccessSize::Word:
    {
      CPU::SafeReadMemoryWord(address, &value);
    }
    break;
  }

  value_changed = (value != old_value);
}

MemoryWatchList::MemoryWatchList() = default;

MemoryWatchList::~MemoryWatchList()
{
  UnregisterForFrameEndFreezeWrites();
}

void MemoryWatchList::RegisterForFrameEndFreezeWrites()
{
  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  if (m_frame_end_registered)
    return;
  s_memory_watch_frame_end_lists.push_back(this);
  m_frame_end_registered = true;
}

void MemoryWatchList::UnregisterForFrameEndFreezeWrites()
{
  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  if (!m_frame_end_registered)
    return;
  s_memory_watch_frame_end_lists.erase(
    std::remove(s_memory_watch_frame_end_lists.begin(), s_memory_watch_frame_end_lists.end(), this),
    s_memory_watch_frame_end_lists.end());
  m_frame_end_registered = false;
}

void MemoryWatchList::ApplyFrameEndFreezeWritesForAllLists()
{
  // Hold registry mutex for the whole pass so Unregister() (e.g. window teardown) cannot
  // remove/destroy a list while we are calling into it.
  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  for (MemoryWatchList* list : s_memory_watch_frame_end_lists)
  {
    if (list)
      list->ApplyFrameEndFreezeWrites();
  }
}

bool MemoryWatchList::IsAnyRegisteredFrozenMemoryTouchingAddressRange(u32 address, MemoryAccessSize size)
{
  const PhysicalMemoryAddress base = CPU::VirtualAddressToPhysical(static_cast<VirtualMemoryAddress>(address));
  const u64 range_end = static_cast<u64>(base) + static_cast<u64>(MemoryAccessSizeToByteCount(size));

  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  for (MemoryWatchList* list : s_memory_watch_frame_end_lists)
  {
    if (!list)
      continue;

    const EntryVector entries = list->GetEntries();
    for (const Entry& e : entries)
    {
      if (!e.freeze || IsSeparatorRowDescription(e.description))
        continue;

      const PhysicalMemoryAddress eb = CPU::VirtualAddressToPhysical(static_cast<VirtualMemoryAddress>(e.address));
      const u64 eb_end = static_cast<u64>(eb) + static_cast<u64>(MemoryAccessSizeToByteCount(e.size));
      if (static_cast<u64>(base) < eb_end && static_cast<u64>(eb) < range_end)
        return true;
    }
  }

  return false;
}

void MemoryWatchList::CollectRegisteredFrozenPhysicalRanges(std::vector<FrozenPhysicalRange>* out)
{
  if (!out)
    return;

  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  for (MemoryWatchList* list : s_memory_watch_frame_end_lists)
  {
    if (!list)
      continue;

    const EntryVector entries = list->GetEntries();
    for (const Entry& e : entries)
    {
      if (!e.freeze || IsSeparatorRowDescription(e.description))
        continue;

      FrozenPhysicalRange range{};
      range.start = CPU::VirtualAddressToPhysical(static_cast<VirtualMemoryAddress>(e.address));
      range.byte_length = MemoryAccessSizeToByteCount(e.size);
      out->push_back(range);
    }
  }
}

bool MemoryWatchList::HasAnyRegisteredFrozenEntry()
{
  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  for (MemoryWatchList* list : s_memory_watch_frame_end_lists)
  {
    if (!list)
      continue;

    const EntryVector entries = list->GetEntries();
    for (const Entry& e : entries)
    {
      if (e.freeze && !IsSeparatorRowDescription(e.description))
        return true;
    }
  }

  return false;
}

void MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(u32 address, u32 byte_length)
{
  if (byte_length == 0)
    return;

  const PhysicalMemoryAddress base = CPU::VirtualAddressToPhysical(static_cast<VirtualMemoryAddress>(address));
  const u64 range_end = static_cast<u64>(base) + static_cast<u64>(byte_length);

  std::lock_guard<std::mutex> reg_lock(s_memory_watch_frame_end_registry_mutex);
  for (MemoryWatchList* list : s_memory_watch_frame_end_lists)
  {
    if (list)
      list->UpdateFrozenEntriesFromMemoryForPhysicalRange(base, range_end);
  }
}

std::optional<MemoryWatchList::Entry> MemoryWatchList::GetEntryByAddress(u32 address) const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (const Entry& entry : m_entries)
  {
    if (entry.address == address)
      return entry;
  }

  return std::nullopt;
}

MemoryWatchList::EntryVector MemoryWatchList::GetEntries() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return m_entries;
}

MemoryWatchList::Entry MemoryWatchList::GetEntry(u32 index) const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  if (index >= m_entries.size())
    return Entry{};
  return m_entries[index];
}

u32 MemoryWatchList::GetEntryCount() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return static_cast<u32>(m_entries.size());
}

bool MemoryWatchList::HasEntriesChanged() const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  return m_entries_changed;
}

bool MemoryWatchList::AddEntry(std::string description, u32 address, MemoryAccessSize size, bool is_signed, bool freeze,
                               DisplayType display_type, bool allow_duplicate_address, bool no_memory_update,
                               bool big_endian)
{
  Entry entry{};
  entry.description = std::move(description);
  entry.address = address;
  entry.size = size;
  entry.is_signed = is_signed;
  entry.display_type = display_type;
  entry.freeze = freeze;
  entry.big_endian = big_endian;
  return AddEntry(std::move(entry), allow_duplicate_address, no_memory_update);
}

bool MemoryWatchList::AddEntry(Entry entry, bool allow_duplicate_address, bool no_memory_update)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  const bool is_separator = IsSeparatorRowDescription(entry.description);

  if (!allow_duplicate_address && !is_separator)
  {
    for (const Entry& existing : m_entries)
    {
      if (!IsSeparatorRowDescription(existing.description) && existing.address == entry.address && existing.size == entry.size)
        return false;
    }
  }

  entry.display_type = is_separator ? DisplayType::Hex : entry.display_type;
  entry.is_signed = (entry.display_type == DisplayType::Signed) || entry.is_signed;
  entry.big_endian = !is_separator && entry.big_endian;
  entry.change_count = is_separator ? 0 : entry.change_count;
  entry.freeze = !is_separator && entry.freeze;
  entry.changed = false;

  if (is_separator)
  {
    entry.address = 0;
    entry.value = 0;
    entry.previous_value = 0;
    entry.original_value = 0;
  }
  else if (no_memory_update)
  {
    entry.value = MaskValueForSize(entry.value, entry.size);
    entry.previous_value = MaskValueForSize(entry.previous_value, entry.size);
    entry.original_value = MaskValueForSize(entry.original_value, entry.size);
  }
  else
  {
    UpdateEntryValue(&entry);
    entry.previous_value = entry.value;
    entry.original_value = entry.value;
    entry.change_count = 0;
  }

  m_entries.push_back(std::move(entry));
  m_entries_changed = true;
  return true;
}

bool MemoryWatchList::GetEntryFreeze(u32 index) const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  if (index >= m_entries.size())
    return false;

  return m_entries[index].freeze;
}

void MemoryWatchList::RemoveEntry(u32 index)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  if (index >= m_entries.size())
    return;

  m_entries.erase(m_entries.begin() + index);
  m_entries_changed = true;
}

bool MemoryWatchList::RemoveEntryByAddress(u32 address)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
  {
    if (it->address == address)
    {
      m_entries.erase(it);
      m_entries_changed = true;
      return true;
    }
  }

  return false;
}

void MemoryWatchList::SetEntryDescription(u32 index, std::string description)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  if (index >= m_entries.size())
    return;

  Entry& entry = m_entries[index];
  entry.description = std::move(description);
  m_entries_changed = true;
}

void MemoryWatchList::SetEntryFreeze(u32 index, bool freeze)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  if (index >= m_entries.size())
    return;

  Entry& entry = m_entries[index];
  if (entry.freeze == freeze)
    return;

  entry.freeze = freeze;
  m_entries_changed = true;
}

void MemoryWatchList::SetEntryValue(u32 index, u32 value)
{
  u32 address = 0;
  u32 byte_length = 0;
  {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    if (index >= m_entries.size())
      return;

    Entry& entry = m_entries[index];
    SetEntryValue(&entry, value);
    address = entry.address;
    byte_length = MemoryAccessSizeToByteCount(entry.size);
  }

  UpdateRegisteredFrozenMemoryAfterPoke(address, byte_length);
}

bool MemoryWatchList::RemoveEntryByDescription(const char* description)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  bool result = false;
  for (auto it = m_entries.begin(); it != m_entries.end();)
  {
    if (it->description == description)
    {
      it = m_entries.erase(it);
      result = true;
      m_entries_changed = true;
      continue;
    }

    ++it;
  }

  return result;
}

void MemoryWatchList::UpdateValues(const PreviousValueMode previous_value_mode)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (Entry& entry : m_entries)
  {
    if (IsSeparatorRowDescription(entry.description))
      continue;

    const u32 old_value = entry.value;
    u32 current_value = old_value;
    if (ReadEntryMemoryValue(entry, &current_value))
    {
      if (entry.freeze && current_value != old_value)
      {
        SetEntryValue(&entry, old_value);
        current_value = old_value;
      }
    }
    else
    {
      current_value = old_value;
    }

    entry.changed = (current_value != old_value);
    switch (previous_value_mode)
    {
      case PreviousValueMode::LastFrame:
        entry.previous_value = old_value;
        if (entry.changed)
          entry.change_count++;
        break;

      case PreviousValueMode::LastChange:
        if (entry.changed)
        {
          entry.previous_value = old_value;
          entry.change_count++;
        }
        break;

      case PreviousValueMode::Original:
        entry.previous_value = entry.original_value;
        break;
    }

    entry.value = current_value;
  }
}

bool MemoryWatchList::ReadCurrentMemoryValue(const u32 index, u32* out_value) const
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  if (index >= m_entries.size() || !out_value)
    return false;

  return ReadEntryMemoryValue(m_entries[index], out_value);
}

void MemoryWatchList::ResetPreviousValues(const PreviousValueMode previous_value_mode)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (Entry& entry : m_entries)
  {
    if (IsSeparatorRowDescription(entry.description))
      continue;

    UpdateEntryValue(&entry);
    entry.previous_value =
      (previous_value_mode == PreviousValueMode::Original) ? entry.original_value : entry.value;
    entry.changed = false;
  }
}

void MemoryWatchList::ClearChangeCounts()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (Entry& entry : m_entries)
    entry.change_count = 0;
}

void MemoryWatchList::SetEntries(EntryVector entries, bool entries_changed)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  m_entries = std::move(entries);
  m_entries_changed = entries_changed;
}

void MemoryWatchList::ClearEntries()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  m_entries.clear();
  m_entries_changed = false;
}

void MemoryWatchList::ApplyFrameEndFreezeWrites()
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (Entry& entry : m_entries)
  {
    if (!entry.freeze || IsSeparatorRowDescription(entry.description))
      continue;

    const u32 frozen_target = MaskValueForSize(entry.value, entry.size);
    u32 memory_value = 0;
    if (!ReadEntryMemoryValue(entry, &memory_value) || memory_value == frozen_target)
      continue;

    SetEntryValue(&entry, frozen_target);
  }
}

void MemoryWatchList::UpdateFrozenEntriesFromMemoryForPhysicalRange(PhysicalMemoryAddress base, u64 range_end)
{
  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  for (Entry& entry : m_entries)
  {
    if (!entry.freeze || IsSeparatorRowDescription(entry.description))
      continue;

    const PhysicalMemoryAddress entry_base =
      CPU::VirtualAddressToPhysical(static_cast<VirtualMemoryAddress>(entry.address));
    const u64 entry_end = static_cast<u64>(entry_base) + static_cast<u64>(MemoryAccessSizeToByteCount(entry.size));
    if (static_cast<u64>(base) >= entry_end || static_cast<u64>(entry_base) >= range_end)
      continue;

    u32 current_value = 0;
    if (!ReadEntryMemoryValue(entry, &current_value))
      continue;

    current_value = MaskValueForSize(current_value, entry.size);
    if (entry.value == current_value)
      continue;

    entry.changed = true;
    entry.value = current_value;
  }
}

void MemoryWatchList::SetEntryValue(Entry* entry, u32 value)
{
  const u32 masked_value = MaskValueForSize(value, entry->size);
  const u32 write_value = entry->big_endian ? SwapValueForEndianness(masked_value, entry->size) : masked_value;

  switch (entry->size)
  {
    case MemoryAccessSize::Byte:
      CPU::SafeWriteMemoryByte(entry->address, Truncate8(write_value));
      break;

    case MemoryAccessSize::HalfWord:
      CPU::SafeWriteMemoryHalfWord(entry->address, Truncate16(write_value));
      break;

    case MemoryAccessSize::Word:
      CPU::SafeWriteMemoryWord(entry->address, write_value);
      break;
  }

  entry->changed = (entry->value != masked_value);
  entry->value = masked_value;
}

void MemoryWatchList::UpdateEntryValue(Entry* entry)
{
  if (IsSeparatorRowDescription(entry->description))
  {
    entry->address = 0;
    entry->value = 0;
    entry->changed = false;
    return;
  }

  u32 current_value = 0;
  if (ReadEntryMemoryValue(*entry, &current_value))
    entry->value = current_value;
  else
    entry->value = 0;

  entry->changed = false;
}

bool MemoryWatchList::LoadFromFile(const char* path, Error* error)
{
  std::optional<std::string> file_data = FileSystem::ReadFileToString(path, error);
  if (!file_data.has_value())
  {
    Error::AddPrefixFmt(error, "Failed to read {}: ", Path::GetFileName(path));
    return false;
  }

  EntryVector new_entries;
  const std::string_view extension = Path::GetExtension(path);
  const size_t first_non_whitespace = file_data->find_first_not_of(" \t\r\n");
  const bool looks_like_yaml =
    (first_non_whitespace == std::string::npos || (*file_data)[first_non_whitespace] == '-');
  const bool use_legacy_format =
    StringUtil::EqualNoCase(extension, "wch") || (!looks_like_yaml && file_data->find('\t') != std::string::npos);

  if (use_legacy_format)
  {
    const std::string_view file_view(*file_data);
    for (size_t start = 0; start <= file_data->size();)
    {
      const size_t end = file_view.find('\n', start);
      std::string_view line = file_view.substr(start, (end == std::string::npos) ? std::string::npos : (end - start));
      if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);

      start = (end == std::string::npos) ? (file_data->size() + 1) : (end + 1);
      if (line.empty() || line.starts_with("SystemID"))
        continue;

      std::array<std::string_view, 6> parts{};
      size_t field_start = 0;
      bool parse_failed = false;
      for (size_t i = 0; i < 5; i++)
      {
        const size_t tab_pos = line.find('\t', field_start);
        if (tab_pos == std::string::npos)
        {
          parse_failed = true;
          break;
        }

        parts[i] = line.substr(field_start, tab_pos - field_start);
        field_start = tab_pos + 1;
      }
      if (parse_failed)
        continue;

      parts[5] = line.substr(field_start);
      if (parts[1].empty() || parts[2].empty())
        continue;

      if (parts[1].front() == 'S' || parts[2].front() == '_')
      {
        Entry entry{};
        entry.description = std::string(kSeparatorPrefix).append(parts[5]);
        new_entries.push_back(std::move(entry));
        continue;
      }

      const std::optional<u32> parsed_address = StringUtil::FromChars<u32>(std::string(parts[0]), 16);
      const std::optional<MemoryAccessSize> parsed_size = ParseLegacySizeChar(parts[1].front());
      const std::optional<DisplayType> parsed_display_type = ParseLegacyDisplayTypeChar(parts[2].front());
      if (!parsed_address.has_value() || !parsed_size.has_value() || !parsed_display_type.has_value())
        continue;

      Entry entry{};
      entry.description = std::string(parts[5]);
      entry.address = ResolveLegacyDomainAddress(parts[4], parsed_address.value());
      entry.size = parsed_size.value();
      entry.display_type = parsed_display_type.value();
      entry.is_signed = (entry.display_type == DisplayType::Signed);
      entry.freeze = false;
      entry.big_endian = (!parts[3].empty() && parts[3].front() != '0');
      UpdateEntryValue(&entry);
      entry.previous_value = entry.value;
      entry.original_value = entry.value;
      entry.change_count = 0;
      new_entries.push_back(std::move(entry));
    }
  }
  else
  {
    ryml::Tree yaml = ryml::parse_in_place(
      to_csubstr(path), c4::substr(reinterpret_cast<char*>(file_data->data()), file_data->size()));
    const ryml::ConstNodeRef root = yaml.rootref();

    new_entries.reserve(root.num_children());
    for (const ryml::ConstNodeRef& child : root.cchildren())
    {
      Entry entry{};
      std::string_view address;
      std::string_view size;
      std::string_view display_type;
      std::optional<u32> parsed_address;
      if (!GetStringFromObject(child, "description", &entry.description) ||
          !GetStringFromObject(child, "address", &address) || !GetStringFromObject(child, "size", &size) ||
          !GetIntFromObject(child, "freeze", &entry.freeze) ||
          !(parsed_address = StringUtil::FromCharsWithOptionalBase<u32>(address)).has_value() ||
          (size != "byte" && size != "halfword" && size != "word"))
      {
        Error::SetStringView(error, "One or more required fields are missing in the memory watch entry.");
        return false;
      }

      GetIntFromObject(child, "isSigned", &entry.is_signed);
      GetIntFromObject(child, "bigEndian", &entry.big_endian);
      entry.address = parsed_address.value();
      entry.size = (size == "byte") ? MemoryAccessSize::Byte :
                   ((size == "halfword") ? MemoryAccessSize::HalfWord : MemoryAccessSize::Word);

      if (GetStringFromObject(child, "displayType", &display_type))
      {
        if (display_type == "hex")
          entry.display_type = DisplayType::Hex;
        else if (display_type == "signed")
          entry.display_type = DisplayType::Signed;
        else if (display_type == "unsigned")
          entry.display_type = DisplayType::Unsigned;
        else if (display_type == "binary")
          entry.display_type = DisplayType::Binary;
        else if (display_type == "float")
          entry.display_type = DisplayType::Float;
        else if (display_type == "fixed12_4")
          entry.display_type = DisplayType::Fixed12_4;
        else if (display_type == "fixed20_12")
          entry.display_type = DisplayType::Fixed20_12;
        else if (display_type == "fixed16_16")
          entry.display_type = DisplayType::Fixed16_16;
        else
          entry.display_type = entry.is_signed ? DisplayType::Signed : DisplayType::Hex;
      }
      else
      {
        entry.display_type = entry.is_signed ? DisplayType::Signed : DisplayType::Hex;
      }

      entry.is_signed = (entry.display_type == DisplayType::Signed) || entry.is_signed;
      if (IsSeparatorRowDescription(entry.description))
      {
        entry.address = 0;
        entry.value = 0;
        entry.previous_value = 0;
        entry.original_value = 0;
      }
      else
      {
        UpdateEntryValue(&entry);
        entry.previous_value = entry.value;
        entry.original_value = entry.value;
      }

      new_entries.push_back(std::move(entry));
    }
  }

  const size_t loaded_count = new_entries.size();
  {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    m_entries = std::move(new_entries);
    m_entries_changed = false;
  }

  DEV_LOG("Loaded {} entries from {}", loaded_count, Path::GetFileName(path));
  return true;
}

bool MemoryWatchList::SaveToFile(const char* path, Error* error)
{
  EntryVector entries_copy;
  {
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    entries_copy = m_entries;
  }

  std::string buf;
  auto appender = std::back_inserter(buf);
  if (StringUtil::EqualNoCase(Path::GetExtension(path), "wch"))
  {
    fmt::format_to(appender, "SystemID PSX\n");
    for (const Entry& entry : entries_copy)
    {
      if (IsSeparatorRowDescription(entry.description))
      {
        fmt::format_to(appender, "0\tS\t_\t1\t\t{}\n", GetSeparatorRowText(entry.description));
        continue;
      }

      const std::string_view domain_name = GetLegacyDomainNameForAddress(entry.address);
      const u32 domain_address = GetLegacyDomainAddress(entry.address);
      const int address_width = StringUtil::EqualNoCase(domain_name, kLegacyScratchpadDomain) ? 3 : 6;
      const std::string address_string = fmt::format("{:0{}X}", domain_address, address_width);
      fmt::format_to(appender, "{}\t{}\t{}\t{}\t{}\t{}\n", address_string, GetLegacySizeChar(entry.size),
                     GetLegacyDisplayTypeChar(entry.display_type), entry.big_endian ? 1 : 0, domain_name,
                     entry.description);
    }
  }
  else
  {
    for (const Entry& entry : entries_copy)
    {
      fmt::format_to(appender, "- description: {}\n", entry.description);
      fmt::format_to(appender, "  address: 0x{:08x}\n", entry.address);
      fmt::format_to(appender, "  size: {}\n",
                     (entry.size == MemoryAccessSize::Byte) ?
                       "byte" :
                       ((entry.size == MemoryAccessSize::HalfWord) ? "halfword" : "word"));
      fmt::format_to(appender, "  isSigned: {}\n", ((entry.display_type == DisplayType::Signed) || entry.is_signed) ? 1 : 0);
      fmt::format_to(appender, "  displayType: {}\n",
                     (entry.display_type == DisplayType::Hex)        ? "hex" :
                     (entry.display_type == DisplayType::Signed)     ? "signed" :
                     (entry.display_type == DisplayType::Unsigned)   ? "unsigned" :
                     (entry.display_type == DisplayType::Binary)     ? "binary" :
                     (entry.display_type == DisplayType::Float)      ? "float" :
                     (entry.display_type == DisplayType::Fixed12_4)  ? "fixed12_4" :
                     (entry.display_type == DisplayType::Fixed20_12) ? "fixed20_12" :
                                                                      "fixed16_16");
      fmt::format_to(appender, "  bigEndian: {}\n", entry.big_endian ? 1 : 0);
      fmt::format_to(appender, "  freeze: {}\n", entry.freeze ? 1 : 0);
    }
  }

  const std::optional<std::string> current_file = FileSystem::ReadFileToString(path);
  if (current_file.has_value() && current_file.value() == buf)
  {
    DEV_LOG("Memory watch list unchanged, not saving to {}", Path::GetFileName(path));
    std::lock_guard<std::recursive_mutex> lock(m_mutex);
    m_entries_changed = false;
    return true;
  }

  if (!FileSystem::WriteStringToFile(path, buf, error))
  {
    Error::AddPrefixFmt(error, "Failed to write {}: ", Path::GetFileName(path));
    return false;
  }

  std::lock_guard<std::recursive_mutex> lock(m_mutex);
  m_entries_changed = false;
  return true;
}
