// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "duckstation_mcpserver.h"
#include "mainwindow.h"

#include "core/core.h"
#include "core/bus.h"
#include "core/cpu_core.h"
#include "core/cpu_core_private.h"
#include "core/cpu_disasm.h"
#include "core/host.h"
#include "core/memory_scanner.h"
#include "core/settings.h"
#include "core/system.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"
#include "common/path.h"
#include "common/sha256_digest.h"
#include "common/small_string.h"
#include "common/string_util.h"

#include "fmt/format.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef __ANDROID__

void QtMcpServerInitialize(MainWindow*) {}

void QtMcpServerSyncFromSettings() {}

bool QtMcpServerHasClients()
{
  return false;
}

#else

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

LOG_CHANNEL(Host);

namespace {

constexpr int kJsonRpcInvalidRequest = -32600;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcInternalError = -32603;
constexpr int kMcpRuntimeError = -32000;

static constexpr u32 MAIN_RAM_DEFAULT_END = 0x80200000u;
static constexpr u32 MAIN_RAM_8MB_END = 0x80800000u;

static std::mutex s_log_mutex;
static std::deque<std::string> s_log_lines;
static constexpr size_t LOG_RING_MAX = 4000;

static void MCPLogCallback(void*, Log::MessageCategory category, const char* function_name, std::string_view message)
{
  Log::Channel ch = Log::UnpackChannel(category);
  const Log::Level lv = Log::UnpackLevel(category);
  std::string line = fmt::format("[{}][{}] {}", Log::GetChannelName(ch), static_cast<int>(lv), message);
  if (function_name && function_name[0] != '\0')
    line += fmt::format(" ({})", function_name);

  std::lock_guard<std::mutex> lock(s_log_mutex);
  s_log_lines.push_back(std::move(line));
  while (s_log_lines.size() > LOG_RING_MAX)
    s_log_lines.pop_front();
}

static bool s_log_sink_registered = false;

static void RegisterMcpLogSink()
{
  if (s_log_sink_registered)
    return;
  Log::RegisterCallback(&MCPLogCallback, nullptr);
  s_log_sink_registered = true;
}

static void UnregisterMcpLogSink()
{
  if (!s_log_sink_registered)
    return;
  Log::UnregisterCallback(&MCPLogCallback, nullptr);
  s_log_sink_registered = false;
}

static std::mutex s_trace_mutex;
static bool s_trace_enabled = false;
static size_t s_trace_capacity = 2048;
static u64 s_trace_seq = 0;
static std::deque<QJsonObject> s_trace_events;

static void AppendTraceEventLocked(QString type, const QJsonObject& payload)
{
  if (!s_trace_enabled)
    return;
  QJsonObject entry;
  entry["seq"] = static_cast<qint64>(++s_trace_seq);
  entry["type"] = std::move(type);
  entry["payload"] = payload;
  s_trace_events.push_back(std::move(entry));
  while (s_trace_events.size() > s_trace_capacity)
    s_trace_events.pop_front();
}

static std::mutex s_watch_mutex;
static std::deque<QJsonObject> s_watch_hits;

static std::mutex s_watch_cb_mutex;
struct WatchCallbackInfo
{
  std::string id;
  std::string watch_type;
  VirtualMemoryAddress base_address;
  u32 size;
};

// Key: (virtual_address << 8) | breakpoint_type.
static std::unordered_map<u64, WatchCallbackInfo> s_watch_cb_registry;

static u64 WatchKey(CPU::BreakpointType t, VirtualMemoryAddress memaddr)
{
  return (static_cast<u64>(memaddr) << 8) | static_cast<u64>(static_cast<u8>(t));
}

static QString HexBytes(const void* data, size_t len);

static bool McpWatchpointCallback(CPU::BreakpointType type, VirtualMemoryAddress pc, VirtualMemoryAddress memaddr)
{
  WatchCallbackInfo info;
  info.id = "unknown";
  info.watch_type = (type == CPU::BreakpointType::Read) ? "read" : "write";
  info.base_address = memaddr;
  info.size = 1;
  {
    const u64 key = WatchKey(type, memaddr);
    std::lock_guard<std::mutex> lock(s_watch_cb_mutex);
    auto it = s_watch_cb_registry.find(key);
    if (it != s_watch_cb_registry.end()) [[likely]]
      info = it->second;
  }

  QJsonObject hit;
  hit["id"] = QString::fromStdString(info.id);
  hit["watch_type"] = QString::fromStdString(info.watch_type);
  hit["watch_address"] = QString::fromStdString(fmt::format("0x{:08x}", info.base_address));
  hit["watch_size"] = static_cast<int>(info.size);
  hit["hit_address"] = QString::fromStdString(fmt::format("0x{:08x}", memaddr));
  hit["hit_width"] = 1;
  hit["breakpoint_granularity"] = QStringLiteral("byte-address");
  hit["cause"] = QStringLiteral("data");
  hit["runtime"] = QJsonObject{{QStringLiteral("pc"), QString::fromStdString(fmt::format("0x{:08x}", pc))},
                               {QStringLiteral("frame"), static_cast<qint64>(System::GetFrameNumber())}};

  {
    std::lock_guard<std::mutex> lock(s_watch_mutex);
    s_watch_hits.push_back(std::move(hit));
    while (s_watch_hits.size() > 2048)
      s_watch_hits.pop_front();
  }

  System::PauseSystem(true);
  return true;
}

static std::mutex s_write_trace_mutex;
static size_t s_write_trace_capacity = 4096;
static std::deque<QJsonObject> s_write_trace_events;
static u64 s_write_trace_seq = 0;
static std::unordered_map<u64, WatchCallbackInfo> s_write_trace_registry;

static bool McpWriteTraceCallback(CPU::BreakpointType type, VirtualMemoryAddress pc, VirtualMemoryAddress memaddr)
{
  if (type != CPU::BreakpointType::Write)
    return true;

  WatchCallbackInfo info;
  info.id = "unknown";
  info.watch_type = "write";
  info.base_address = memaddr;
  info.size = 1;
  {
    std::lock_guard<std::mutex> lock(s_write_trace_mutex);
    auto it = s_write_trace_registry.find(WatchKey(type, memaddr));
    if (it != s_write_trace_registry.end()) [[likely]]
      info = it->second;
  }

  QJsonObject event;
  event["id"] = QString::fromStdString(info.id);
  event["pc"] = QString::fromStdString(fmt::format("0x{:08x}", pc));
  event["address"] = QString::fromStdString(fmt::format("0x{:08x}", memaddr));
  event["watch_address"] = QString::fromStdString(fmt::format("0x{:08x}", info.base_address));
  event["watch_size"] = static_cast<int>(info.size);
  event["frame"] = static_cast<qint64>(System::GetFrameNumber());
  event["timing"] = QStringLiteral("pre-write");

  u32 bits = 0;
  if (CPU::SafeReadInstruction(pc, &bits))
  {
    TinyString text;
    CPU::DisassembleInstruction(&text, pc, bits);
    const u8 bytes[4] = {static_cast<u8>(bits & 0xff), static_cast<u8>((bits >> 8) & 0xff),
                         static_cast<u8>((bits >> 16) & 0xff), static_cast<u8>((bits >> 24) & 0xff)};
    event["opcode"] = QString::fromStdString(fmt::format("0x{:08x}", bits));
    event["bytes"] = HexBytes(bytes, 4);
    event["disasm"] = QString::fromUtf8(text.view());
    const u32 rt = (bits >> 16) & 31u;
    event["rt_index"] = static_cast<int>(rt);
    event["rt_value"] = QString::fromStdString(fmt::format("0x{:08x}", CPU::g_state.regs.r[rt]));
  }

  std::vector<u8> old_bytes(static_cast<size_t>(info.size));
  if (CPU::SafeReadMemoryBytes(info.base_address, old_bytes.data(), info.size))
    event["old_range_hex"] = HexBytes(old_bytes.data(), old_bytes.size());
  std::vector<u8> hit_old_byte(1);
  if (CPU::SafeReadMemoryBytes(memaddr, hit_old_byte.data(), 1))
    event["old_hit_byte_hex"] = HexBytes(hit_old_byte.data(), hit_old_byte.size());

  {
    std::lock_guard<std::mutex> lock(s_write_trace_mutex);
    event["seq"] = static_cast<qint64>(++s_write_trace_seq);
    s_write_trace_events.push_back(std::move(event));
    while (s_write_trace_events.size() > s_write_trace_capacity)
      s_write_trace_events.pop_front();
  }

  return true;
}

static MemoryWatchList s_mcp_freeze_list;
static bool s_mcp_freeze_registered = false;

static void EnsureFreezeListRegistered()
{
  if (!s_mcp_freeze_registered)
  {
    s_mcp_freeze_list.RegisterForFrameEndFreezeWrites();
    s_mcp_freeze_registered = true;
  }
}

static QString HexBytes(const void* data, size_t len)
{
  static constexpr char digs[] = "0123456789abcdef";
  QString s;
  s.resize(int(len * 2));
  const auto* p = static_cast<const u8*>(data);
  for (size_t i = 0; i < len; i++)
  {
    s[int(i * 2)] = QLatin1Char(digs[p[i] >> 4]);
    s[int(i * 2 + 1)] = QLatin1Char(digs[p[i] & 0x0F]);
  }
  return s;
}

static std::optional<u32> ParseU32Address(const QString& s)
{
  const QByteArray utf8 = s.toUtf8();
  const std::string_view sv(utf8.constData(), static_cast<size_t>(utf8.size()));
  return StringUtil::FromCharsWithOptionalBase<u32>(sv);
}

static QString Hex32(u32 value)
{
  return QString::fromStdString(fmt::format("0x{:08x}", value));
}

static QString Hex64(u64 value)
{
  return QString::fromStdString(fmt::format("0x{:016x}", value));
}

static const char* AddressSegmentName(u32 address)
{
  switch (address >> 29)
  {
    case 0:
    case 1:
    case 2:
    case 3:
      return "KUSEG";
    case 4:
      return "KSEG0";
    case 5:
      return "KSEG1";
    default:
      return "KSEG2";
  }
}

static bool IsLikelyPS1Pointer(u32 address)
{
  const u32 physical = CPU::VirtualAddressToPhysical(address);
  return ((address >= 0x80000000u && address < 0x80800000u) || (address >= 0xA0000000u && address < 0xA0800000u)) &&
         physical < Bus::g_ram_size;
}

static u64 FNV1a64(const u8* data, size_t len)
{
  u64 hash = 14695981039346656037ull;
  for (size_t i = 0; i < len; i++)
  {
    hash ^= data[i];
    hash *= 1099511628211ull;
  }
  return hash;
}

static QJsonObject JsonRpcError(QJsonValue id, int code, QString message)
{
  QJsonObject err;
  err["code"] = code;
  err["message"] = std::move(message);
  QJsonObject o;
  o["jsonrpc"] = QStringLiteral("2.0");
  o["id"] = std::move(id);
  o["error"] = std::move(err);
  return o;
}

static QJsonObject JsonRpcResult(QJsonValue id, QJsonObject result)
{
  QJsonObject o;
  o["jsonrpc"] = QStringLiteral("2.0");
  o["id"] = std::move(id);
  o["result"] = std::move(result);
  return o;
}

static QJsonObject McpToolEnvelope(const QJsonObject& data)
{
  QJsonObject text_item;
  text_item["type"] = QStringLiteral("text");
  text_item["text"] = QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
  QJsonArray content;
  content.append(std::move(text_item));
  QJsonObject r;
  r["content"] = std::move(content);
  return r;
}

struct ToolDef
{
  QString name;
  QString description;
  QJsonObject input_schema;
};

static const std::vector<ToolDef>& GetToolTable()
{
  static const std::vector<ToolDef> tools = [] {
    auto obj = [](const char* json) { return QJsonDocument::fromJson(QByteArray(json)).object(); };
    std::vector<ToolDef> t;
    t.push_back({"identity_get",
                 "Return loaded game/emulator identity, memory-map assumptions, current PC context, and a quick RAM hash.",
                 obj(R"({"type":"object","properties":{"ram_hash_address":{"type":"string","default":"0x80010000"},"ram_hash_size":{"type":"integer","default":4096,"minimum":1,"maximum":65536}}})")});
    t.push_back({"memory_read", "Read memory as hex bytes.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"size":{"type":"integer"}},"required":["address","size"]})")});
    t.push_back({"memory_read_batch", "Read multiple memory ranges in one round trip.",
                 obj(R"({"type":"object","properties":{"reads":{"type":"array","items":{"type":"object","properties":{"address":{"type":"string"},"size":{"type":"integer"}},"required":["address","size"]}}},"required":["reads"]})")});
    t.push_back({"memory_read_typed", "Read a typed little-endian value.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"width":{"type":"integer","enum":[1,2,4]},"signed":{"type":"boolean","default":false},"endian":{"type":"string","default":"le"}},"required":["address","width"]})")});
    t.push_back({"memory_write", "Write memory from hex bytes.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"data_hex":{"type":"string"}},"required":["address","data_hex"]})")});
    t.push_back({"pointer_validate", "Classify a PS1 virtual address/pointer and whether it maps to current RAM.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"}},"required":["address"]})")});
    t.push_back({"registers_get", "Fetch CPU registers.", obj(R"({"type":"object"})")});
    t.push_back({"register_set", "Set one CPU register.",
                 obj(R"({"type":"object","properties":{"name":{"type":"string"},"value":{"type":"string"}},"required":["name","value"]})")});
    t.push_back({"breakpoint_add", "Create a breakpoint.",
                 obj(R"({"type":"object","properties":{"type":{"type":"string"},"address":{"type":"string"},"size":{"type":"integer","default":4}},"required":["type","address"]})")});
    t.push_back({"breakpoint_remove", "Remove a breakpoint by id or address.",
                 obj(R"({"type":"object","properties":{"id":{"type":"string"},"address":{"type":"string"}}})")});
    t.push_back({"breakpoints_clear",
                 "Clear breakpoints (all, MCP-only exec, or MCP watch registry).",
                 obj(R"({"type":"object","properties":{"source":{"type":"string"}},"required":["source"]})")});
    t.push_back({"breakpoints_list", "List all breakpoints.", obj(R"({"type":"object"})")});
    t.push_back({"memory_search", "Search RAM for a byte pattern (hex).",
                 obj(R"({"type":"object","properties":{"pattern_hex":{"type":"string"},"start":{"type":"string"},"end":{"type":"string"},"max_hits":{"type":"integer","default":100},"align":{"type":"integer","default":1}},"required":["pattern_hex"]})")});
    t.push_back({"read_log", "Return recent log lines (ring buffer).",
                 obj(R"({"type":"object","properties":{"limit":{"type":"integer","default":200},"contains":{"type":"string"}}})")});
    t.push_back({"lua_eval", "Lua (not available).",
                 obj(R"({"type":"object","properties":{"code":{"type":"string"}},"required":["code"]})")});
    t.push_back({"execution_pause", "Pause emulation.", obj(R"({"type":"object"})")});
    t.push_back({"execution_resume", "Resume emulation.", obj(R"({"type":"object"})")});
    t.push_back({"frame_advance", "Advance frames then pause.",
                 obj(R"({"type":"object","properties":{"count":{"type":"integer","default":1,"minimum":1,"maximum":1000}}})")});
    t.push_back({"step_frames",
                 "Advance frames and optionally sample watched memory before/after each frame, stopping on changes.",
                 obj(R"({"type":"object","properties":{"count":{"type":"integer","default":1,"minimum":1,"maximum":1000},"watch":{"type":"array","items":{"type":"object","properties":{"address":{"type":"string"},"size":{"type":"integer","default":1}}},"stop_on_change":{"type":"boolean","default":false}}})")});
    t.push_back({"memory_change_log",
                 "Sample watched memory ranges once per frame and report frame-boundary value changes.",
                 obj(R"({"type":"object","properties":{"frames":{"type":"integer","default":300,"minimum":1,"maximum":1000},"watch":{"type":"array","items":{"type":"object","properties":{"address":{"type":"string"},"size":{"type":"integer","default":1}}},"stop_on_change":{"type":"boolean","default":false},"max_changes":{"type":"integer","default":1000}},"required":["watch"]})")});
    t.push_back({"write_log_run",
                 "Trace exact writes to address ranges while advancing frames. Events are captured before each write and include PC/disassembly/old bytes.",
                 obj(R"({"type":"object","properties":{"frames":{"type":"integer","default":300,"minimum":1,"maximum":1000},"watch":{"type":"array","items":{"type":"object","properties":{"address":{"type":"string"},"size":{"type":"integer","default":1}}},"capacity":{"type":"integer","default":4096},"max_breakpoints":{"type":"integer","default":4096}},"required":["watch"]})")});
    t.push_back({"write_log_start",
                 "Install non-pausing write trace breakpoints for address ranges.",
                 obj(R"({"type":"object","properties":{"watch":{"type":"array","items":{"type":"object","properties":{"address":{"type":"string"},"size":{"type":"integer","default":1}}},"capacity":{"type":"integer","default":4096},"max_breakpoints":{"type":"integer","default":4096},"clear":{"type":"boolean","default":true}},"required":["watch"]})")});
    t.push_back({"write_log_read", "Read exact write trace events.",
                 obj(R"({"type":"object","properties":{"limit":{"type":"integer","default":100},"clear":{"type":"boolean","default":false}}})")});
    t.push_back({"write_log_stop", "Remove all MCP write trace breakpoints.", obj(R"({"type":"object"})")});
    t.push_back({"step_in", "Step one instruction.", obj(R"({"type":"object"})")});
    t.push_back({"step_over", "Step over.", obj(R"({"type":"object"})")});
    t.push_back({"step_out", "Step out.", obj(R"({"type":"object"})")});
    t.push_back({"state_get", "Execution state.", obj(R"({"type":"object"})")});
    t.push_back({"disasm_window", "Disassemble around address.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"count":{"type":"integer","default":8}}})")});
    t.push_back({"disasm_at_pc", "Disassemble around PC/address.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"before":{"type":"integer","default":4},"after":{"type":"integer","default":8}}})")});
    t.push_back({"callstack_get", "Stack heuristic.", obj(R"({"type":"object"})")});
    t.push_back({"symbols_list", "List MCP-imported symbols.",
                 obj(R"({"type":"object","properties":{"offset":{"type":"integer","default":0},"limit":{"type":"integer","default":1000}}})")});
    t.push_back({"symbols_clear", "Clear MCP symbols.", obj(R"({"type":"object"})")});
    t.push_back({"symbols_import", "Import symbols.",
                 obj(R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})")});
    t.push_back({"symbols_resolve_address", "Resolve address to symbol.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"}},"required":["address"]})")});
    t.push_back({"symbols_resolve_name", "Resolve name to symbols.",
                 obj(R"({"type":"object","properties":{"name":{"type":"string"},"exact":{"type":"boolean","default":true}},"required":["name"]})")});
    t.push_back({"watchpoint_add", "Add read/write watchpoint.",
                 obj(R"({"type":"object","properties":{"type":{"type":"string"},"address":{"type":"string"},"size":{"type":"integer","default":4}},"required":["type","address"]})")});
    t.push_back({"watchpoint_remove", "Remove watchpoint.",
                 obj(R"({"type":"object","properties":{"id":{"type":"string"},"address":{"type":"string"}}})")});
    t.push_back({"watchpoint_read", "Read watch hits.",
                 obj(R"({"type":"object","properties":{"limit":{"type":"integer","default":50},"clear":{"type":"boolean","default":false}}})")});
    t.push_back({"watchpoint_wait", "Wait for watch hits.",
                 obj(R"({"type":"object","properties":{"timeout_ms":{"type":"integer","default":5000},"poll_ms":{"type":"integer","default":50},"min_hits":{"type":"integer","default":1},"clear_before":{"type":"boolean","default":false},"clear_after":{"type":"boolean","default":false}}})")});
    t.push_back({"trace_start", "Start MCP trace buffer.",
                 obj(R"({"type":"object","properties":{"capacity":{"type":"integer","default":2048},"clear":{"type":"boolean","default":true}}})")});
    t.push_back({"trace_stop", "Stop MCP trace buffer.", obj(R"({"type":"object"})")});
    t.push_back({"trace_read", "Read MCP trace events.",
                 obj(R"({"type":"object","properties":{"limit":{"type":"integer","default":100},"clear":{"type":"boolean","default":false}}})")});
    t.push_back({"savestate_list", "List save states with slot scope, timestamp, title/serial, and optional checksum.",
                 obj(R"({"type":"object","properties":{"include_checksum":{"type":"boolean","default":true},"include_extended":{"type":"boolean","default":true}}})")});
    t.push_back({"savestate_save", "Save state.", obj(R"({"type":"object","properties":{"slot":{"type":"integer"},"name":{"type":"string"},"global":{"type":"boolean","default":false}}})")});
    t.push_back({"savestate_load", "Load state.", obj(R"({"type":"object","properties":{"slot":{"type":"integer"},"name":{"type":"string"},"global":{"type":"boolean","default":false}}})")});
    t.push_back({"savestate_delete", "Delete state.", obj(R"({"type":"object","properties":{"slot":{"type":"integer"},"name":{"type":"string"},"global":{"type":"boolean","default":false}}})")});
    t.push_back({"memory_freeze_add", "Add memory freeze.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"width":{"type":"integer"},"value_hex":{"type":"string"},"endian":{"type":"string","default":"le"}},"required":["address","width","value_hex"]})")});
    t.push_back({"memory_freeze_remove", "Remove memory freeze.",
                 obj(R"({"type":"object","properties":{"address":{"type":"string"},"width":{"type":"integer"}},"required":["address","width"]})")});
    t.push_back({"memory_freeze_list", "List freezes.", obj(R"({"type":"object"})")});
    t.push_back({"memory_freeze_clear", "Clear freezes.", obj(R"({"type":"object"})")});
    return t;
  }();
  return tools;
}

static QJsonArray BuildToolsArray()
{
  QJsonArray tools;
  for (const ToolDef& def : GetToolTable())
  {
    QJsonObject t;
    t["name"] = def.name;
    t["description"] = def.description;
    t["inputSchema"] = def.input_schema;
    tools.append(std::move(t));
  }
  return tools;
}

static const ToolDef* FindTool(QStringView name)
{
  for (const ToolDef& def : GetToolTable())
  {
    if (def.name == name)
      return &def;
  }
  return nullptr;
}

static QJsonArray BuildMethodArray()
{
  QJsonArray methods;
  auto add = [&methods](const char* name, const char* description, const char* example) {
    QJsonObject m;
    m["name"] = QString::fromUtf8(name);
    m["description"] = QString::fromUtf8(description);
    m["example"] = QJsonDocument::fromJson(QByteArray(example)).object();
    methods.append(std::move(m));
  };

  add("initialize", "MCP initialization handshake.", R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  add("tools/list", "List callable MCP tools and input schemas.",
      R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
  add("tools/call", "Call a tool by name with arguments.",
      R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"state_get","arguments":{}}})");
  add("list_methods", "List DuckStation bridge JSON-RPC methods with examples.",
      R"({"jsonrpc":"2.0","id":4,"method":"list_methods","params":{}})");
  add("help", "Return overview help or details for one tool/method.",
      R"({"jsonrpc":"2.0","id":5,"method":"help","params":{"tool":"identity_get"}})");
  add("schema", "Return all tool schemas or the schema for one tool.",
      R"({"jsonrpc":"2.0","id":6,"method":"schema","params":{"tool":"memory_read_batch"}})");
  return methods;
}

static QJsonObject ToolHelpObject(const ToolDef& def)
{
  QJsonObject o;
  o["name"] = def.name;
  o["description"] = def.description;
  o["inputSchema"] = def.input_schema;
  QJsonObject call;
  call["jsonrpc"] = QStringLiteral("2.0");
  call["id"] = 1;
  call["method"] = QStringLiteral("tools/call");
  call["params"] = QJsonObject{{QStringLiteral("name"), def.name}, {QStringLiteral("arguments"), QJsonObject()}};
  o["example"] = call;
  return o;
}

static std::mutex s_symbols_mutex;
static std::vector<std::pair<u32, std::string>> s_symbols;

static void SymbolsInsert(u32 addr, std::string name)
{
  std::lock_guard<std::mutex> lock(s_symbols_mutex);
  auto it = std::lower_bound(
    s_symbols.begin(), s_symbols.end(), addr,
    [](const std::pair<u32, std::string>& a, u32 k) { return a.first < k; });
  if (it != s_symbols.end() && it->first == addr)
    it->second = std::move(name);
  else
    s_symbols.insert(it, {addr, std::move(name)});
}

static void SymbolsClear()
{
  std::lock_guard<std::mutex> lock(s_symbols_mutex);
  s_symbols.clear();
}

static std::optional<std::pair<u32, std::string>> SymbolsResolveAddressLocked(u32 addr)
{
  auto it = std::upper_bound(
    s_symbols.begin(), s_symbols.end(), addr,
    [](u32 k, const std::pair<u32, std::string>& a) { return k < a.first; });
  if (it == s_symbols.begin())
    return std::nullopt;
  --it;
  return *it;
}

struct BreakpointTrack
{
  CPU::BreakpointType type;
  VirtualMemoryAddress address;
};

static std::mutex s_bp_mutex;
static std::unordered_map<std::string, BreakpointTrack> s_breakpoints_by_id;
static u64 s_bp_counter = 0;

static std::string AllocateId(const char* prefix)
{
  return fmt::format("{}-{}", prefix, ++s_bp_counter);
}

static std::optional<CPU::BreakpointType> ParseBpType(const QString& s)
{
  if (s == QStringLiteral("exec"))
    return CPU::BreakpointType::Execute;
  if (s == QStringLiteral("read"))
    return CPU::BreakpointType::Read;
  if (s == QStringLiteral("write"))
    return CPU::BreakpointType::Write;
  return std::nullopt;
}

static QJsonObject DisasmLinesJson(u32 start_address, int count)
{
  QJsonArray lines;
  for (int i = 0; i < count; i++)
  {
    const u32 pc = start_address + static_cast<u32>(i * 4);
    u32 bits = 0;
    if (!CPU::SafeReadInstruction(pc, &bits))
      break;
    TinyString text;
    CPU::DisassembleInstruction(&text, pc, bits);
    const u8 bytes[4] = {static_cast<u8>(bits & 0xff), static_cast<u8>((bits >> 8) & 0xff),
                         static_cast<u8>((bits >> 16) & 0xff), static_cast<u8>((bits >> 24) & 0xff)};
    QJsonObject line;
    line["pc"] = Hex32(pc);
    line["opcode"] = Hex32(bits);
    line["bytes"] = HexBytes(bytes, 4);
    line["text"] = QString::fromUtf8(text.view());
    lines.append(std::move(line));
  }
  QJsonObject o;
  o["lines"] = lines;
  return o;
}

static s32 NormalizeSaveSlot(int slot_arg)
{
  if (slot_arg >= 0 && slot_arg <= 8)
    return static_cast<s32>(slot_arg + 1);
  if (slot_arg >= 1 && slot_arg <= System::PER_GAME_SAVE_STATE_SLOTS)
    return static_cast<s32>(slot_arg);
  return -999;
}

static MemoryAccessSize WidthToAccessSize(int w)
{
  if (w == 1)
    return MemoryAccessSize::Byte;
  if (w == 2)
    return MemoryAccessSize::HalfWord;
  if (w == 4)
    return MemoryAccessSize::Word;
  throw std::runtime_error("width must be 1, 2, or 4");
}

static void LogicalToBytes(u32 logical, u8 width, bool little_endian, u8* out)
{
  if (width == 1)
  {
    out[0] = static_cast<u8>(logical & 0xff);
    return;
  }
  if (width == 2)
  {
    logical &= 0xffff;
    if (little_endian)
    {
      out[0] = static_cast<u8>(logical & 0xff);
      out[1] = static_cast<u8>((logical >> 8) & 0xff);
    }
    else
    {
      out[0] = static_cast<u8>((logical >> 8) & 0xff);
      out[1] = static_cast<u8>(logical & 0xff);
    }
    return;
  }
  if (little_endian)
  {
    out[0] = static_cast<u8>(logical & 0xff);
    out[1] = static_cast<u8>((logical >> 8) & 0xff);
    out[2] = static_cast<u8>((logical >> 16) & 0xff);
    out[3] = static_cast<u8>((logical >> 24) & 0xff);
  }
  else
  {
    out[0] = static_cast<u8>((logical >> 24) & 0xff);
    out[1] = static_cast<u8>((logical >> 16) & 0xff);
    out[2] = static_cast<u8>((logical >> 8) & 0xff);
    out[3] = static_cast<u8>(logical & 0xff);
  }
}

struct MemorySampleRange
{
  u32 address;
  u32 size;
};

static std::vector<u8> ReadMemoryBytesOrThrow(u32 address, u32 size)
{
  if (size == 0 || size > 65536)
    throw std::runtime_error("invalid memory read size");
  std::vector<u8> buf(static_cast<size_t>(size));
  if (!CPU::SafeReadMemoryBytes(address, buf.data(), size))
    throw std::runtime_error("read failed");
  return buf;
}

static MemorySampleRange ParseMemorySampleRange(const QJsonObject& obj)
{
  const auto addr = ParseU32Address(obj.value(QStringLiteral("address")).toString());
  const int size = obj.value(QStringLiteral("size")).toInt(1);
  if (!addr || size <= 0 || size > 65536)
    throw std::runtime_error("invalid watch/read address or size");
  return MemorySampleRange{*addr, static_cast<u32>(size)};
}

static std::vector<MemorySampleRange> ParseMemorySampleRanges(const QJsonArray& arr, int max_count, u32 max_total_bytes)
{
  if (arr.isEmpty())
    throw std::runtime_error("watch/read list is empty");
  if (arr.size() > max_count)
    throw std::runtime_error("too many watch/read entries");

  std::vector<MemorySampleRange> ranges;
  ranges.reserve(static_cast<size_t>(arr.size()));
  u32 total = 0;
  for (const QJsonValue& value : arr)
  {
    if (!value.isObject())
      throw std::runtime_error("watch/read entries must be objects");
    MemorySampleRange range = ParseMemorySampleRange(value.toObject());
    if (range.size > max_total_bytes || total > (max_total_bytes - range.size))
      throw std::runtime_error("watch/read byte budget exceeded");
    total += range.size;
    ranges.push_back(range);
  }
  return ranges;
}

static QJsonObject MemoryReadResultJson(u32 address, const std::vector<u8>& bytes)
{
  QJsonObject o;
  o["address"] = Hex32(address);
  o["size"] = static_cast<int>(bytes.size());
  o["data_hex"] = HexBytes(bytes.data(), bytes.size());
  return o;
}

static QJsonObject PointerValidationJson(u32 address)
{
  const u32 physical = CPU::VirtualAddressToPhysical(address);
  const bool maps_to_ram = physical < Bus::g_ram_size;
  QJsonObject o;
  o["address"] = Hex32(address);
  o["segment"] = QString::fromUtf8(AddressSegmentName(address));
  o["physical"] = Hex32(physical);
  o["maps_to_current_ram"] = maps_to_ram;
  o["is_likely_ps1_pointer"] = IsLikelyPS1Pointer(address);
  o["ram_size"] = static_cast<qint64>(Bus::g_ram_size);
  o["ram_mask"] = Hex32(Bus::g_ram_mask);
  return o;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // /EHsc may be off for Qt targets; cross-thread tool exceptions are captured here
#endif
template<typename F>
static auto RunOnCoreThreadSync(F&& func) -> std::invoke_result_t<F>
{
  using ResultType = std::invoke_result_t<F>;

  if (Host::IsOnCoreThread())
    return func();

  std::exception_ptr exception;
  if constexpr (std::is_void_v<ResultType>)
  {
    Host::RunOnCoreThread(
      [&]() {
        try
        {
          func();
        }
        catch (...)
        {
          exception = std::current_exception();
        }
      },
      true);
    if (exception)
      std::rethrow_exception(exception);
  }
  else
  {
    std::optional<ResultType> result;
    Host::RunOnCoreThread(
      [&]() {
        try
        {
          result.emplace(func());
        }
        catch (...)
        {
          exception = std::current_exception();
        }
      },
      true);
    if (exception)
      std::rethrow_exception(exception);
    return std::move(result.value());
  }
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

static QJsonArray SampleMemoryRanges(const std::vector<MemorySampleRange>& ranges)
{
  QJsonArray samples;
  for (const MemorySampleRange& range : ranges)
  {
    std::vector<u8> bytes =
      RunOnCoreThreadSync([&]() { return ReadMemoryBytesOrThrow(range.address, range.size); });
    samples.append(MemoryReadResultJson(range.address, bytes));
  }
  return samples;
}

static bool AdvanceOneFrameSynchronously()
{
  if (Host::IsOnCoreThread())
    throw std::runtime_error("synchronous frame advance must run off the core thread");

  bool valid = false;
  u32 start_frame = 0;
  RunOnCoreThreadSync([&]() {
    valid = System::IsValid();
    if (!valid)
      return;
    start_frame = System::GetFrameNumber();
    System::DoFrameStep();
  });
  if (!valid)
    return false;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool frame_advanced = false;

  while (System::IsValid())
  {
    if (System::GetFrameNumber() != start_frame)
      frame_advanced = true;
    if (frame_advanced && System::IsPaused())
      break;
    if (!frame_advanced && System::IsPaused())
      break;

    if (std::chrono::steady_clock::now() >= deadline)
      break;

    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  return frame_advanced;
}

static int AdvanceFramesSynchronously(int frames)
{
  int advanced = 0;
  for (; advanced < frames; advanced++)
  {
    if (!AdvanceOneFrameSynchronously())
      break;
  }
  return advanced;
}

static QJsonArray StepFramesAndLogChanges(const std::vector<MemorySampleRange>& ranges, int frames, bool stop_on_change,
                                          int max_changes, int* out_frames_advanced)
{
  std::vector<std::vector<u8>> previous;
  previous.reserve(ranges.size());
  for (const MemorySampleRange& range : ranges)
    previous.push_back(RunOnCoreThreadSync([&]() { return ReadMemoryBytesOrThrow(range.address, range.size); }));

  QJsonArray changes;
  int advanced = 0;
  for (; advanced < frames; advanced++)
  {
    if (!AdvanceOneFrameSynchronously())
      break;

    bool changed_this_frame = false;
    for (size_t i = 0; i < ranges.size(); i++)
    {
      std::vector<u8> current =
        RunOnCoreThreadSync([&]() { return ReadMemoryBytesOrThrow(ranges[i].address, ranges[i].size); });
      if (current != previous[i])
      {
        QJsonObject change;
        change["frame"] = static_cast<qint64>(System::GetFrameNumber());
        change["frame_offset"] = advanced + 1;
        change["address"] = Hex32(ranges[i].address);
        change["size"] = static_cast<int>(ranges[i].size);
        change["previous_hex"] = HexBytes(previous[i].data(), previous[i].size());
        change["current_hex"] = HexBytes(current.data(), current.size());
        changes.append(std::move(change));
        previous[i] = std::move(current);
        changed_this_frame = true;
        if (changes.size() >= max_changes)
          break;
      }
    }

    if ((stop_on_change && changed_this_frame) || changes.size() >= max_changes)
    {
      advanced++;
      break;
    }
  }

  if (out_frames_advanced)
    *out_frames_advanced = advanced;
  return changes;
}

static void ClearWriteTraceBreakpoints()
{
  std::vector<VirtualMemoryAddress> addresses;
  {
    std::lock_guard<std::mutex> lock(s_write_trace_mutex);
    addresses.reserve(s_write_trace_registry.size());
    for (const auto& kv : s_write_trace_registry)
      addresses.push_back(static_cast<VirtualMemoryAddress>(kv.first >> 8));
    s_write_trace_registry.clear();
  }
  for (const VirtualMemoryAddress address : addresses)
    CPU::RemoveBreakpoint(CPU::BreakpointType::Write, address);
}

static QJsonObject ReadWriteTraceEvents(int limit, bool clear)
{
  if (limit <= 0)
    limit = 100;
  if (limit > 100000)
    limit = 100000;

  QJsonArray events;
  size_t capacity = 0;
  size_t installed = 0;
  {
    std::lock_guard<std::mutex> lock(s_write_trace_mutex);
    capacity = s_write_trace_capacity;
    installed = s_write_trace_registry.size();
    const size_t start = s_write_trace_events.size() > static_cast<size_t>(limit) ?
                           s_write_trace_events.size() - static_cast<size_t>(limit) :
                           0;
    for (size_t i = start; i < s_write_trace_events.size(); i++)
      events.append(s_write_trace_events[i]);
    if (clear)
      s_write_trace_events.clear();
  }

  QJsonObject o;
  o["count"] = events.size();
  o["capacity"] = static_cast<qint64>(capacity);
  o["installed_breakpoints"] = static_cast<qint64>(installed);
  o["events"] = events;
  return o;
}

static QJsonObject InstallWriteTraceRanges(const std::vector<MemorySampleRange>& ranges, int capacity, int max_breakpoints,
                                           bool clear_events)
{
  if (capacity < 32)
    capacity = 32;
  if (capacity > 100000)
    capacity = 100000;
  if (max_breakpoints <= 0 || max_breakpoints > 65536)
    max_breakpoints = 4096;

  u32 total = 0;
  for (const MemorySampleRange& range : ranges)
  {
    if (range.size > static_cast<u32>(max_breakpoints) || total > (static_cast<u32>(max_breakpoints) - range.size))
      throw std::runtime_error("write trace breakpoint budget exceeded");
    total += range.size;
  }

  ClearWriteTraceBreakpoints();
  {
    std::lock_guard<std::mutex> lock(s_write_trace_mutex);
    s_write_trace_capacity = static_cast<size_t>(capacity);
    if (clear_events)
    {
      s_write_trace_events.clear();
      s_write_trace_seq = 0;
    }
  }

  std::vector<VirtualMemoryAddress> installed_addresses;
  installed_addresses.reserve(total);
  int range_index = 0;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // /EHsc may be off for Qt targets; rollback still needs catch-all cleanup
#endif
  try
  {
    for (const MemorySampleRange& range : ranges)
    {
      const std::string id = fmt::format("wlog-{}", ++range_index);
      for (u32 offset = 0; offset < range.size; offset++)
      {
        const VirtualMemoryAddress address = range.address + offset;
        if (!CPU::AddBreakpointWithCallback(CPU::BreakpointType::Write, address, &McpWriteTraceCallback))
          throw std::runtime_error("failed to add write trace breakpoint (duplicate address/type?)");
        installed_addresses.push_back(address);
        std::lock_guard<std::mutex> lock(s_write_trace_mutex);
        s_write_trace_registry[WatchKey(CPU::BreakpointType::Write, address)] =
          WatchCallbackInfo{id, "write", range.address, range.size};
      }
    }
  }
  catch (...)
  {
    for (const VirtualMemoryAddress address : installed_addresses)
      CPU::RemoveBreakpoint(CPU::BreakpointType::Write, address);
    {
      std::lock_guard<std::mutex> lock(s_write_trace_mutex);
      for (const VirtualMemoryAddress address : installed_addresses)
        s_write_trace_registry.erase(WatchKey(CPU::BreakpointType::Write, address));
    }
    throw;
  }
#ifdef _MSC_VER
#pragma warning(pop)
#endif

  QJsonObject o;
  o["installed_breakpoints"] = static_cast<qint64>(installed_addresses.size());
  o["range_count"] = static_cast<int>(ranges.size());
  o["capacity"] = capacity;
  o["timing"] = QStringLiteral("pre-write");
  o["note"] = QStringLiteral("Events include old bytes before the write plus PC/disassembly/register context; per-event new bytes are not available from this pre-write callback.");
  return o;
}

static QJsonObject CallToolOnCore(QStringView name, const QJsonObject& args);

static QJsonObject ProcessRequest(const QJsonObject& request)
{
  const QJsonValue id = request.value(QStringLiteral("id"));

  if (!request.contains(QStringLiteral("jsonrpc")) || request.value(QStringLiteral("jsonrpc")).toString() !=
                                                         QStringLiteral("2.0"))
  {
    return JsonRpcError(id, kJsonRpcInvalidRequest, QStringLiteral("jsonrpc must be 2.0"));
  }

  if (!request.contains(QStringLiteral("method")) || !request.value(QStringLiteral("method")).isString())
  {
    return JsonRpcError(id, kJsonRpcInvalidRequest, QStringLiteral("method must be a string"));
  }

  const QString method = request.value(QStringLiteral("method")).toString();
  const QJsonObject params = request.value(QStringLiteral("params")).toObject();

  if (method == QStringLiteral("initialize"))
  {
    QJsonObject caps;
    caps["tools"] = QJsonObject();
    QJsonObject si;
    si["name"] = QStringLiteral("duckstation-mcp");
    si["version"] = QStringLiteral("0.1.0");
    QJsonObject res;
    res["protocolVersion"] = QStringLiteral("2024-11-05");
    res["serverInfo"] = si;
    res["capabilities"] = caps;
    return JsonRpcResult(id, res);
  }

  if (method == QStringLiteral("tools/list"))
  {
    QJsonObject res;
    res["tools"] = BuildToolsArray();
    return JsonRpcResult(id, res);
  }

  if (method == QStringLiteral("list_methods"))
  {
    QJsonObject res;
    res["methods"] = BuildMethodArray();
    res["tools"] = BuildToolsArray();
    return JsonRpcResult(id, res);
  }

  if (method == QStringLiteral("help"))
  {
    QJsonObject res;
    const QString tool = params.value(QStringLiteral("tool")).toString();
    const QString method_name = params.value(QStringLiteral("method")).toString();
    if (!tool.isEmpty())
    {
      const ToolDef* def = FindTool(tool);
      if (!def)
        return JsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("unknown tool"));
      res["tool"] = ToolHelpObject(*def);
    }
    else if (!method_name.isEmpty())
    {
      for (const QJsonValue& value : BuildMethodArray())
      {
        const QJsonObject obj = value.toObject();
        if (obj.value(QStringLiteral("name")).toString() == method_name)
        {
          res["method"] = obj;
          return JsonRpcResult(id, res);
        }
      }
      return JsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("unknown method"));
    }
    else
    {
      res["summary"] = QStringLiteral("DuckStation MCP bridge. Use tools/list for MCP tools, list_methods for JSON-RPC methods, schema for machine-readable tool schemas.");
      res["methods"] = BuildMethodArray();
      res["tool_count"] = static_cast<int>(GetToolTable().size());
      res["high_value_tools"] =
        QJsonArray{QStringLiteral("identity_get"), QStringLiteral("memory_read_batch"),
                   QStringLiteral("memory_read_typed"), QStringLiteral("step_frames"),
                   QStringLiteral("memory_change_log"), QStringLiteral("write_log_run"),
                   QStringLiteral("savestate_list")};
    }
    return JsonRpcResult(id, res);
  }

  if (method == QStringLiteral("schema"))
  {
    QJsonObject res;
    const QString tool = params.value(QStringLiteral("tool")).toString();
    if (!tool.isEmpty())
    {
      const ToolDef* def = FindTool(tool);
      if (!def)
        return JsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("unknown tool"));
      res["tool"] = ToolHelpObject(*def);
    }
    else
    {
      res["tools"] = BuildToolsArray();
    }
    return JsonRpcResult(id, res);
  }

  if (method == QStringLiteral("tools/call"))
  {
    if (!params.contains(QStringLiteral("name")) || !params.value(QStringLiteral("name")).isString())
      return JsonRpcError(id, kJsonRpcInvalidParams, QStringLiteral("missing tool name"));

    const QString tool_name = params.value(QStringLiteral("name")).toString();
    const QJsonObject arguments = params.value(QStringLiteral("arguments")).toObject();

    QJsonObject tool_result;
    QString tool_error;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // /EHsc may be off for Qt targets; still need tool error propagation
#endif
    auto invoke_tool = [&] {
        try
        {
          tool_result = CallToolOnCore(tool_name, arguments);
        }
        catch (const std::exception& e)
        {
          tool_error = QString::fromUtf8(e.what());
        }
        catch (...)
        {
          tool_error = QStringLiteral("unknown tool error");
        }
    };

    // Waiting tools must not run on the core thread. They either poll MCP-owned queues or schedule one-frame core
    // actions and then wait on this socket thread until the frame boundary is reached.
    if (tool_name == QStringLiteral("watchpoint_wait") || tool_name == QStringLiteral("frame_advance") ||
        tool_name == QStringLiteral("step_frames") || tool_name == QStringLiteral("memory_change_log") ||
        tool_name == QStringLiteral("write_log_run"))
      invoke_tool();
    else
      Host::RunOnCoreThread(invoke_tool, true);
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    if (!tool_error.isEmpty())
      return JsonRpcError(id, kMcpRuntimeError, std::move(tool_error));

    {
      std::lock_guard<std::mutex> lock(s_trace_mutex);
      AppendTraceEventLocked(QStringLiteral("tool_call"),
                             QJsonObject{{QStringLiteral("name"), tool_name},
                                         {QStringLiteral("arguments"), QJsonValue(arguments)},
                                         {QStringLiteral("result"), QJsonValue(tool_result)}});
    }

    return JsonRpcResult(id, McpToolEnvelope(tool_result));
  }

  return JsonRpcError(id, kJsonRpcMethodNotFound, QStringLiteral("unknown method"));
}

// --- tool implementations (must run on core thread) ---

static QJsonObject CallToolOnCore(QStringView name, const QJsonObject& args)
{
  const bool need_system = !(name == QStringLiteral("identity_get") || name == QStringLiteral("read_log") ||
                             name == QStringLiteral("trace_read") || name == QStringLiteral("trace_start") ||
                             name == QStringLiteral("trace_stop") || name == QStringLiteral("watchpoint_read") ||
                             name == QStringLiteral("watchpoint_wait") || name == QStringLiteral("write_log_read") ||
                             name == QStringLiteral("write_log_stop") || name == QStringLiteral("savestate_list"));
  if (need_system && !System::IsValid())
    throw std::runtime_error("no active system");

  if (name == QStringLiteral("identity_get"))
  {
    u32 hash_address = 0x80010000u;
    if (args.contains(QStringLiteral("ram_hash_address")))
    {
      const auto a = ParseU32Address(args.value(QStringLiteral("ram_hash_address")).toString());
      if (!a)
        throw std::runtime_error("invalid ram_hash_address");
      hash_address = *a;
    }
    int hash_size = args.value(QStringLiteral("ram_hash_size")).toInt(4096);
    if (hash_size <= 0 || hash_size > 65536)
      throw std::runtime_error("ram_hash_size must be 1..65536");

    QJsonObject game;
    game["valid"] = System::IsValid();
    game["title"] = QString::fromStdString(System::GetGameTitle());
    game["serial"] = QString::fromStdString(System::GetGameSerial());
    game["path"] = QString::fromStdString(System::GetGamePath());
    game["game_hash"] = Hex64(System::GetGameHash());
    game["game_hash_id"] = QString::fromStdString(System::GetGameHashId(System::GetGameHash()));
    if (!System::GetGameSerial().empty())
    {
      const DiscRegion region = System::GetRegionForSerial(System::GetGameSerial());
      game["disc_region"] = QString::fromUtf8(Settings::GetDiscRegionName(region));
    }

    QJsonObject runtime;
    runtime["state"] = static_cast<int>(System::GetState());
    runtime["running"] = (System::GetState() == System::State::Running);
    runtime["paused"] = System::IsPaused();
    runtime["frame"] = static_cast<qint64>(System::GetFrameNumber());
    runtime["pc"] = Hex32(System::IsValid() ? CPU::g_state.pc : 0);
    runtime["pc_segment"] = QString::fromUtf8(AddressSegmentName(System::IsValid() ? CPU::g_state.pc : 0));
    runtime["pc_physical"] = Hex32(System::IsValid() ? CPU::VirtualAddressToPhysical(CPU::g_state.pc) : 0);

    QJsonObject memory;
    memory["ram_size"] = static_cast<qint64>(Bus::g_ram_size);
    memory["ram_mask"] = Hex32(Bus::g_ram_mask);
    memory["ram_8mb_enabled"] = g_settings.cpu_enable_8mb_ram;
    memory["kuseg_ram_base"] = QStringLiteral("0x00000000");
    memory["kseg0_ram_base"] = QStringLiteral("0x80000000");
    memory["kseg1_ram_base"] = QStringLiteral("0xa0000000");
    memory["ram_hash_address"] = Hex32(hash_address);
    memory["ram_hash_size"] = hash_size;
    if (System::IsValid())
    {
      std::vector<u8> bytes = ReadMemoryBytesOrThrow(hash_address, static_cast<u32>(hash_size));
      memory["ram_hash_fnv1a64"] = Hex64(FNV1a64(bytes.data(), bytes.size()));
      const auto digest = SHA256Digest::GetDigest(bytes.data(), bytes.size());
      memory["ram_hash_sha256"] = QString::fromStdString(SHA256Digest::DigestToString(digest));
    }

    QJsonObject o;
    o["game"] = game;
    o["runtime"] = runtime;
    o["memory"] = memory;
    o["savestate_note"] = QStringLiteral("savestate_list reports per-game and global slot metadata; loaded-state source is not tracked by this bridge yet.");
    return o;
  }

  if (name == QStringLiteral("memory_read"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    const int size = args.value(QStringLiteral("size")).toInt();
    if (!addr || size <= 0 || size > 65536)
      throw std::runtime_error("invalid address/size");
    return MemoryReadResultJson(addr.value(), ReadMemoryBytesOrThrow(addr.value(), static_cast<u32>(size)));
  }

  if (name == QStringLiteral("memory_read_batch"))
  {
    const QJsonArray reads_arg = args.value(QStringLiteral("reads")).toArray();
    const std::vector<MemorySampleRange> reads = ParseMemorySampleRanges(reads_arg, 512, 1024 * 1024);
    QJsonArray arr;
    for (const MemorySampleRange& read : reads)
    {
      QJsonObject row;
      row["address"] = Hex32(read.address);
      row["size"] = static_cast<int>(read.size);
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // /EHsc may be off for Qt targets; per-read failures should stay local
#endif
      try
      {
        std::vector<u8> bytes = ReadMemoryBytesOrThrow(read.address, read.size);
        row["ok"] = true;
        row["data_hex"] = HexBytes(bytes.data(), bytes.size());
      }
      catch (const std::exception& e)
      {
        row["ok"] = false;
        row["error"] = QString::fromUtf8(e.what());
      }
#ifdef _MSC_VER
#pragma warning(pop)
#endif
      arr.append(std::move(row));
    }
    QJsonObject o;
    o["reads"] = arr;
    o["count"] = arr.size();
    return o;
  }

  if (name == QStringLiteral("memory_read_typed"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    const int width = args.value(QStringLiteral("width")).toInt();
    if (!addr || (width != 1 && width != 2 && width != 4))
      throw std::runtime_error("invalid address/width");
    const QString endian = args.value(QStringLiteral("endian")).toString(QStringLiteral("le")).toLower();
    if (endian != QStringLiteral("le") && endian != QStringLiteral("be"))
      throw std::runtime_error("endian must be le or be");
    const bool little = (endian == QStringLiteral("le"));
    const bool is_signed = args.value(QStringLiteral("signed")).toBool(false);
    std::vector<u8> bytes = ReadMemoryBytesOrThrow(addr.value(), static_cast<u32>(width));
    u32 value = 0;
    for (int i = 0; i < width; i++)
    {
      const int shift = little ? (i * 8) : ((width - 1 - i) * 8);
      value |= static_cast<u32>(bytes[static_cast<size_t>(i)]) << shift;
    }

    qint64 signed_value = value;
    if (is_signed)
    {
      if (width == 1)
        signed_value = static_cast<qint64>(static_cast<s8>(value));
      else if (width == 2)
        signed_value = static_cast<qint64>(static_cast<s16>(value));
      else
        signed_value = static_cast<qint64>(static_cast<s32>(value));
    }

    QJsonObject o;
    o["address"] = Hex32(addr.value());
    o["width"] = width;
    o["endian"] = endian;
    o["signed"] = is_signed;
    o["data_hex"] = HexBytes(bytes.data(), bytes.size());
    o["value"] = is_signed ? signed_value : static_cast<qint64>(value);
    o["value_hex"] = Hex32(value);
    if (width == 4)
      o["pointer"] = PointerValidationJson(value);
    return o;
  }

  if (name == QStringLiteral("memory_write"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    const QString hex = args.value(QStringLiteral("data_hex")).toString();
    if (!addr)
      throw std::runtime_error("invalid address");
    const auto bytes = StringUtil::DecodeHex(hex.toStdString());
    if (!bytes || bytes->empty())
      throw std::runtime_error("invalid data_hex");
    if (!CPU::SafeWriteMemoryBytes(addr.value(), bytes->data(), static_cast<u32>(bytes->size())))
      throw std::runtime_error("write failed");
    MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(addr.value(), static_cast<u32>(bytes->size()));
    CPU::ClearICache();
    QJsonObject o;
    o["address"] = QString::fromStdString(fmt::format("0x{:08x}", addr.value()));
    o["bytes_written"] = static_cast<int>(bytes->size());
    return o;
  }

  if (name == QStringLiteral("registers_get"))
  {
    QJsonArray gpr;
    QJsonArray gpr_hex;
    for (u32 i = 0; i < 32; i++)
    {
      const u32 value = CPU::g_state.regs.r[i];
      gpr.append(static_cast<qint64>(value));
      gpr_hex.append(QString::fromStdString(fmt::format("0x{:08x}", value)));
    }

    QJsonObject named_registers;
    for (const CPU::DebuggerRegisterListEntry& entry : CPU::g_debugger_register_list)
      named_registers[QString::fromUtf8(entry.name)] = QString::fromStdString(fmt::format("0x{:08x}", *entry.value_ptr));

    QJsonObject o;
    o["pc"] = static_cast<qint64>(CPU::g_state.pc);
    o["hi"] = static_cast<qint64>(CPU::g_state.regs.hi);
    o["lo"] = static_cast<qint64>(CPU::g_state.regs.lo);
    o["npc"] = static_cast<qint64>(CPU::g_state.npc);
    o["pc_hex"] = QString::fromStdString(fmt::format("0x{:08x}", CPU::g_state.pc));
    o["hi_hex"] = QString::fromStdString(fmt::format("0x{:08x}", CPU::g_state.regs.hi));
    o["lo_hex"] = QString::fromStdString(fmt::format("0x{:08x}", CPU::g_state.regs.lo));
    o["npc_hex"] = QString::fromStdString(fmt::format("0x{:08x}", CPU::g_state.npc));
    o["frame"] = static_cast<qint64>(System::GetFrameNumber());
    o["gpr"] = gpr;
    o["gpr_hex"] = gpr_hex;
    o["registers"] = named_registers;
    o["running"] = (System::GetState() == System::State::Running);
    return o;
  }

  if (name == QStringLiteral("pointer_validate"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    if (!addr)
      throw std::runtime_error("invalid address");
    return PointerValidationJson(addr.value());
  }

  if (name == QStringLiteral("register_set"))
  {
    const QString reg_name = args.value(QStringLiteral("name")).toString();
    const auto val = ParseU32Address(args.value(QStringLiteral("value")).toString());
    if (!val)
      throw std::runtime_error("invalid value");
    const QByteArray utf8 = reg_name.toUtf8();
    const std::string_view rname(utf8.constData(), static_cast<size_t>(utf8.size()));
    for (const CPU::DebuggerRegisterListEntry& e : CPU::g_debugger_register_list)
    {
      if (rname == e.name)
      {
        *e.value_ptr = val.value();
        QJsonObject o;
        o["name"] = reg_name;
        o["value"] = static_cast<qint64>(val.value());
        o["value_hex"] = QString::fromStdString(fmt::format("0x{:08x}", val.value()));
        return o;
      }
    }
    throw std::runtime_error("unknown register name");
  }

  if (name == QStringLiteral("breakpoint_add"))
  {
    const auto t = ParseBpType(args.value(QStringLiteral("type")).toString());
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    if (!t || !addr)
      throw std::runtime_error("type/address required");
    if (!CPU::AddBreakpoint(*t, addr.value(), false, true))
      throw std::runtime_error("failed to add breakpoint (duplicate?)");
    const std::string id = AllocateId("bp");
    {
      std::lock_guard<std::mutex> lock(s_bp_mutex);
      s_breakpoints_by_id[id] = BreakpointTrack{*t, addr.value()};
    }
    QJsonObject o;
    o["id"] = QString::fromStdString(id);
    o["address"] = QString::fromStdString(fmt::format("0x{:08x}", addr.value()));
    o["type"] = args.value(QStringLiteral("type")).toString();
    o["size"] = args.value(QStringLiteral("size")).toInt(4);
    return o;
  }

  if (name == QStringLiteral("breakpoint_remove"))
  {
    if (args.contains(QStringLiteral("id")))
    {
      const std::string id = args.value(QStringLiteral("id")).toString().toStdString();
      std::lock_guard<std::mutex> lock(s_bp_mutex);
      auto it = s_breakpoints_by_id.find(id);
      if (it == s_breakpoints_by_id.end())
        throw std::runtime_error("breakpoint id not found");
      const bool ok = CPU::RemoveBreakpoint(it->second.type, it->second.address);
      s_breakpoints_by_id.erase(it);
      QJsonObject o;
      o["removed"] = ok;
      o["id"] = QString::fromStdString(id);
      return o;
    }
    if (args.contains(QStringLiteral("address")))
    {
      const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
      if (!addr)
        throw std::runtime_error("invalid address");
      std::vector<std::string> removed_ids;
      bool any = false;
      {
        std::lock_guard<std::mutex> lock(s_bp_mutex);
        for (auto it = s_breakpoints_by_id.begin(); it != s_breakpoints_by_id.end();)
        {
          if ((it->second.address & 0x0FFFFFFFu) == (addr.value() & 0x0FFFFFFFu))
          {
            any = CPU::RemoveBreakpoint(it->second.type, it->second.address) || any;
            removed_ids.push_back(it->first);
            it = s_breakpoints_by_id.erase(it);
          }
          else
          {
            ++it;
          }
        }
      }
      if (!any && removed_ids.empty())
        throw std::runtime_error("breakpoint address not found");
      QJsonArray arr;
      for (const std::string& s : removed_ids)
        arr.append(QString::fromStdString(s));
      QJsonObject o;
      o["removed"] = any;
      o["ids"] = arr;
      return o;
    }
    throw std::runtime_error("id or address required");
  }

  if (name == QStringLiteral("breakpoints_clear"))
  {
    const QString src = args.value(QStringLiteral("source")).toString();
    if (src == QStringLiteral("all") || src == QStringLiteral("*"))
    {
      CPU::ClearBreakpoints();
      {
        std::lock_guard<std::mutex> lock(s_bp_mutex);
        s_breakpoints_by_id.clear();
      }
      {
        std::lock_guard<std::mutex> wlock(s_watch_cb_mutex);
        s_watch_cb_registry.clear();
      }
      {
        std::lock_guard<std::mutex> wlock(s_write_trace_mutex);
        s_write_trace_registry.clear();
      }
      QJsonObject o;
      o["source"] = QStringLiteral("all");
      o["removed"] = -1;
      return o;
    }
    if (src == QStringLiteral("MCP"))
    {
      u32 n = 0;
      std::lock_guard<std::mutex> lock(s_bp_mutex);
      for (auto it = s_breakpoints_by_id.begin(); it != s_breakpoints_by_id.end();)
      {
        if (CPU::RemoveBreakpoint(it->second.type, it->second.address))
          n++;
        it = s_breakpoints_by_id.erase(it);
      }
      QJsonObject o;
      o["source"] = src;
      o["removed"] = static_cast<qint64>(n);
      return o;
    }
    if (src == QStringLiteral("MCP-WATCH"))
    {
      std::vector<std::pair<CPU::BreakpointType, VirtualMemoryAddress>> pairs;
      {
        std::lock_guard<std::mutex> wlock(s_watch_cb_mutex);
        pairs.reserve(s_watch_cb_registry.size());
        for (const auto& kv : s_watch_cb_registry)
        {
          const VirtualMemoryAddress addr = static_cast<u32>(kv.first >> 8);
          const auto t = static_cast<CPU::BreakpointType>(kv.first & 0xFF);
          pairs.emplace_back(t, addr);
        }
        s_watch_cb_registry.clear();
      }
      u32 n = 0;
      for (const auto& pr : pairs)
      {
        if (CPU::RemoveBreakpoint(pr.first, pr.second))
          n++;
      }
      QJsonObject o;
      o["source"] = src;
      o["removed"] = static_cast<qint64>(n);
      return o;
    }
    if (src == QStringLiteral("MCP-WRITE"))
    {
      const size_t count = [&] {
        std::lock_guard<std::mutex> lock(s_write_trace_mutex);
        return s_write_trace_registry.size();
      }();
      ClearWriteTraceBreakpoints();
      QJsonObject o;
      o["source"] = src;
      o["removed"] = static_cast<qint64>(count);
      return o;
    }
    throw std::runtime_error("unsupported source (use all, MCP, MCP-WATCH, or MCP-WRITE)");
  }

  if (name == QStringLiteral("breakpoints_list"))
  {
    const CPU::BreakpointList list = CPU::CopyBreakpointList(true, true);
    QJsonArray arr;
    for (const CPU::Breakpoint& bp : list)
    {
      QJsonObject b;
      b["address"] = QString::fromStdString(fmt::format("0x{:08x}", bp.address));
      b["type"] = QString::fromUtf8(CPU::GetBreakpointTypeName(bp.type));
      b["width"] = 4;
      b["enabled"] = bp.enabled;
      b["hit_count"] = static_cast<qint64>(bp.hit_count);
      b["source"] = bp.callback ? QStringLiteral("MCP-WATCH") : QStringLiteral("other");
      arr.append(std::move(b));
    }
    QJsonObject o;
    o["breakpoints"] = arr;
    o["count"] = arr.size();
    return o;
  }

  if (name == QStringLiteral("memory_search"))
  {
    const QString pat_hex = args.value(QStringLiteral("pattern_hex")).toString();
    const auto pat = StringUtil::DecodeHex(pat_hex.toStdString());
    if (!pat || pat->empty() || pat->size() > 256)
      throw std::runtime_error("invalid pattern_hex");

    const bool ram8 = g_settings.cpu_enable_8mb_ram;
    const u32 default_end = ram8 ? MAIN_RAM_8MB_END : MAIN_RAM_DEFAULT_END;

    u32 start = 0x80000000u;
    if (args.contains(QStringLiteral("start")))
    {
      const auto s = ParseU32Address(args.value(QStringLiteral("start")).toString());
      if (!s)
        throw std::runtime_error("invalid start");
      start = *s;
    }
    u32 end = default_end;
    if (args.contains(QStringLiteral("end")))
    {
      const auto e = ParseU32Address(args.value(QStringLiteral("end")).toString());
      if (!e)
        throw std::runtime_error("invalid end");
      end = *e;
    }
    if (end <= start)
      throw std::runtime_error("end must be > start");
    if ((static_cast<u64>(end) - start) > 0x01000000ull)
      throw std::runtime_error("range too large (max 16 MiB)");

    int max_hits = args.value(QStringLiteral("max_hits")).toInt(100);
    if (max_hits <= 0 || max_hits > 10000)
      throw std::runtime_error("max_hits must be 1..10000");
    int align = args.value(QStringLiteral("align")).toInt(1);
    if (align <= 0 || align > 4096)
      throw std::runtime_error("align must be 1..4096");

    QJsonArray hits;
    const size_t pat_len = pat->size();
    for (u32 addr = start; addr + pat_len <= end && hits.size() < max_hits; addr += static_cast<u32>(align))
    {
      bool match = true;
      for (size_t i = 0; i < pat_len; i++)
      {
        u8 b = 0;
        if (!CPU::SafeReadMemoryByte(addr + static_cast<u32>(i), &b) || b != (*pat)[i])
        {
          match = false;
          break;
        }
      }
      if (match)
        hits.append(QString::fromStdString(fmt::format("0x{:08x}", addr)));
    }
    QJsonObject o;
    o["start"] = QString::fromStdString(fmt::format("0x{:08x}", start));
    o["end"] = QString::fromStdString(fmt::format("0x{:08x}", end));
    o["pattern_hex"] = pat_hex;
    o["hits"] = hits;
    o["hit_count"] = hits.size();
    return o;
  }

  if (name == QStringLiteral("read_log"))
  {
    int limit = args.value(QStringLiteral("limit")).toInt(200);
    if (limit <= 0 || limit > 5000)
      throw std::runtime_error("limit must be 1..5000");
    const QString needle = args.value(QStringLiteral("contains")).toString();

    std::deque<std::string> copy;
    {
      std::lock_guard<std::mutex> lock(s_log_mutex);
      copy = s_log_lines;
    }
    QJsonArray lines;
    size_t start = 0;
    if (copy.size() > static_cast<size_t>(limit))
      start = copy.size() - static_cast<size_t>(limit);
    for (size_t i = start; i < copy.size(); i++)
    {
      const std::string& ln = copy[i];
      if (!needle.isEmpty() && !QString::fromStdString(ln).contains(needle))
        continue;
      lines.append(QString::fromStdString(ln));
    }
    QJsonObject o;
    o["lines"] = lines;
    o["line_count"] = lines.size();
    return o;
  }

  if (name == QStringLiteral("lua_eval"))
  {
    QJsonObject o;
    o["ok"] = false;
    o["error"] = QStringLiteral("DuckStation does not embed a Lua VM for tooling.");
    return o;
  }

  if (name == QStringLiteral("execution_pause"))
  {
    System::PauseSystem(true);
    QJsonObject o;
    o["running"] = (System::GetState() == System::State::Running);
    return o;
  }

  if (name == QStringLiteral("execution_resume"))
  {
    System::PauseSystem(false);
    QJsonObject o;
    o["running"] = (System::GetState() == System::State::Running);
    return o;
  }

  if (name == QStringLiteral("frame_advance"))
  {
    int count = args.value(QStringLiteral("count")).toInt(1);
    if (count < 1 || count > 1000)
      throw std::runtime_error("count must be 1..1000");
    const int advanced = AdvanceFramesSynchronously(count);
    QJsonObject o;
    o["count"] = advanced;
    o["frames_requested"] = count;
    o["frames_advanced"] = advanced;
    o["running"] = (System::GetState() == System::State::Running);
    return o;
  }

  if (name == QStringLiteral("step_frames"))
  {
    int count = args.value(QStringLiteral("count")).toInt(1);
    if (count < 1 || count > 1000)
      throw std::runtime_error("count must be 1..1000");

    const QJsonArray watch_arg = args.value(QStringLiteral("watch")).toArray();
    if (watch_arg.isEmpty())
    {
      const int advanced = AdvanceFramesSynchronously(count);
      QJsonObject o;
      o["frames_requested"] = count;
      o["frames_advanced"] = advanced;
      o["changes"] = QJsonArray();
      o["running"] = (System::GetState() == System::State::Running);
      return o;
    }

    const std::vector<MemorySampleRange> ranges = ParseMemorySampleRanges(watch_arg, 256, 256 * 1024);
    const bool stop_on_change = args.value(QStringLiteral("stop_on_change")).toBool(false);
    int advanced = 0;
    QJsonArray changes = StepFramesAndLogChanges(ranges, count, stop_on_change, 1000, &advanced);
    QJsonObject o;
    o["frames_requested"] = count;
    o["frames_advanced"] = advanced;
    o["stopped_on_change"] = stop_on_change && !changes.isEmpty();
    o["change_count"] = changes.size();
    o["changes"] = changes;
    o["final_samples"] = SampleMemoryRanges(ranges);
    o["running"] = (System::GetState() == System::State::Running);
    return o;
  }

  if (name == QStringLiteral("memory_change_log"))
  {
    int frames = args.value(QStringLiteral("frames")).toInt(300);
    if (frames < 1 || frames > 1000)
      throw std::runtime_error("frames must be 1..1000");
    int max_changes = args.value(QStringLiteral("max_changes")).toInt(1000);
    if (max_changes < 1 || max_changes > 100000)
      throw std::runtime_error("max_changes must be 1..100000");
    const std::vector<MemorySampleRange> ranges =
      ParseMemorySampleRanges(args.value(QStringLiteral("watch")).toArray(), 256, 256 * 1024);
    const bool stop_on_change = args.value(QStringLiteral("stop_on_change")).toBool(false);
    int advanced = 0;
    QJsonArray changes = StepFramesAndLogChanges(ranges, frames, stop_on_change, max_changes, &advanced);
    QJsonObject o;
    o["mode"] = QStringLiteral("frame-sampled");
    o["note"] = QStringLiteral("Changes are sampled after each frame; transient writes that restore the old value within a frame are not reported. Use watchpoint_add for exact single-address read/write breakpoints.");
    o["frames_requested"] = frames;
    o["frames_advanced"] = advanced;
    o["stopped_on_change"] = stop_on_change && !changes.isEmpty();
    o["change_count"] = changes.size();
    o["changes"] = changes;
    o["final_samples"] = SampleMemoryRanges(ranges);
    return o;
  }

  if (name == QStringLiteral("write_log_start"))
  {
    const std::vector<MemorySampleRange> ranges =
      ParseMemorySampleRanges(args.value(QStringLiteral("watch")).toArray(), 256, 4096);
    const int capacity = args.value(QStringLiteral("capacity")).toInt(4096);
    const int max_breakpoints = args.value(QStringLiteral("max_breakpoints")).toInt(4096);
    const bool clear = args.value(QStringLiteral("clear")).toBool(true);
    QJsonObject o = InstallWriteTraceRanges(ranges, capacity, max_breakpoints, clear);
    o["running"] = (System::GetState() == System::State::Running);
    return o;
  }

  if (name == QStringLiteral("write_log_read"))
  {
    const int limit = args.value(QStringLiteral("limit")).toInt(100);
    const bool clear = args.value(QStringLiteral("clear")).toBool(false);
    return ReadWriteTraceEvents(limit, clear);
  }

  if (name == QStringLiteral("write_log_stop"))
  {
    const size_t count = [&] {
      std::lock_guard<std::mutex> lock(s_write_trace_mutex);
      return s_write_trace_registry.size();
    }();
    ClearWriteTraceBreakpoints();
    QJsonObject o;
    o["stopped"] = true;
    o["removed_breakpoints"] = static_cast<qint64>(count);
    return o;
  }

  if (name == QStringLiteral("write_log_run"))
  {
    int frames = args.value(QStringLiteral("frames")).toInt(300);
    if (frames < 1 || frames > 1000)
      throw std::runtime_error("frames must be 1..1000");
    const std::vector<MemorySampleRange> ranges =
      ParseMemorySampleRanges(args.value(QStringLiteral("watch")).toArray(), 256, 4096);
    const int capacity = args.value(QStringLiteral("capacity")).toInt(4096);
    const int max_breakpoints = args.value(QStringLiteral("max_breakpoints")).toInt(4096);
    QJsonObject setup =
      RunOnCoreThreadSync([&]() { return InstallWriteTraceRanges(ranges, capacity, max_breakpoints, true); });
    const int advanced = AdvanceFramesSynchronously(frames);
    QJsonObject events = ReadWriteTraceEvents(capacity, false);
    const size_t count = [&] {
      std::lock_guard<std::mutex> lock(s_write_trace_mutex);
      return s_write_trace_registry.size();
    }();
    RunOnCoreThreadSync([]() { ClearWriteTraceBreakpoints(); });
    QJsonObject o;
    o["setup"] = setup;
    o["frames_requested"] = frames;
    o["frames_advanced"] = advanced;
    o["removed_breakpoints"] = static_cast<qint64>(count);
    o["event_count"] = events.value(QStringLiteral("count")).toInt();
    o["events"] = events.value(QStringLiteral("events"));
    o["final_samples"] = SampleMemoryRanges(ranges);
    o["timing"] = QStringLiteral("pre-write");
    return o;
  }

  if (name == QStringLiteral("step_in"))
  {
    System::SingleStepCPU();
    QJsonObject o;
    o["scheduled"] = QStringLiteral("step_in");
    return o;
  }

  if (name == QStringLiteral("step_over"))
  {
    if (!CPU::AddStepOverBreakpoint())
      System::SingleStepCPU();
    else
      System::PauseSystem(false);
    QJsonObject o;
    o["scheduled"] = QStringLiteral("step_over");
    return o;
  }

  if (name == QStringLiteral("step_out"))
  {
    if (!CPU::AddStepOutBreakpoint())
      throw std::runtime_error("step_out failed");
    System::PauseSystem(false);
    QJsonObject o;
    o["scheduled"] = QStringLiteral("step_out");
    return o;
  }

  if (name == QStringLiteral("state_get"))
  {
    QJsonObject o;
    o["running"] = (System::GetState() == System::State::Running);
    o["paused"] = System::IsPaused();
    o["pc"] = static_cast<qint64>(CPU::g_state.pc);
    o["frame"] = static_cast<qint64>(System::GetFrameNumber());
    o["game_serial"] = QString::fromStdString(System::GetGameSerial());
    {
      std::lock_guard<std::mutex> lock(s_bp_mutex);
      o["mcp_breakpoint_count"] = static_cast<qint64>(s_breakpoints_by_id.size());
    }
    return o;
  }

  if (name == QStringLiteral("disasm_window"))
  {
    u32 address = CPU::g_state.pc;
    if (args.contains(QStringLiteral("address")))
    {
      const auto a = ParseU32Address(args.value(QStringLiteral("address")).toString());
      if (!a)
        throw std::runtime_error("invalid address");
      address = *a;
    }
    int count = args.value(QStringLiteral("count")).toInt(8);
    if (count <= 0 || count > 128)
      throw std::runtime_error("count must be 1..128");
    QJsonObject lines_obj = DisasmLinesJson(address, count);
    QJsonObject out;
    out["address"] = QString::fromStdString(fmt::format("0x{:08x}", address));
    out["count"] = count;
    out["lines"] = lines_obj.value(QStringLiteral("lines"));
    return out;
  }

  if (name == QStringLiteral("disasm_at_pc"))
  {
    u32 focus = CPU::g_state.pc;
    if (args.contains(QStringLiteral("address")))
    {
      const auto a = ParseU32Address(args.value(QStringLiteral("address")).toString());
      if (!a)
        throw std::runtime_error("invalid address");
      focus = *a;
    }
    int before = args.value(QStringLiteral("before")).toInt(4);
    int after = args.value(QStringLiteral("after")).toInt(8);
    if (before < 0 || after < 0 || before + 1 + after > 128)
      throw std::runtime_error("invalid before/after window");
    const u32 start = focus - static_cast<u32>(before) * 4;
    QJsonObject lines_obj = DisasmLinesJson(start, before + 1 + after);
    QJsonObject o;
    o["focus_pc"] = QString::fromStdString(fmt::format("0x{:08x}", focus));
    o["start_pc"] = QString::fromStdString(fmt::format("0x{:08x}", start));
    o["before"] = before;
    o["after"] = after;
    o["lines"] = lines_obj.value(QStringLiteral("lines"));
    return o;
  }

  if (name == QStringLiteral("callstack_get"))
  {
    const u32 pc = CPU::g_state.pc;
    QJsonArray frames;
    QJsonObject cur;
    cur["kind"] = QStringLiteral("current");
    cur["pc"] = QString::fromStdString(fmt::format("0x{:08x}", pc));
    {
      std::lock_guard<std::mutex> lock(s_symbols_mutex);
      if (auto sym = SymbolsResolveAddressLocked(pc))
      {
        cur["symbol"] = QString::fromStdString(sym->second);
        cur["symbol_base"] = QString::fromStdString(fmt::format("0x{:08x}", sym->first));
        cur["offset"] = static_cast<qint64>(pc - sym->first);
      }
    }
    frames.append(cur);

    const u32 sp = CPU::g_state.regs.sp;
    for (int i = 0; i < 32; i++)
    {
      u32 word = 0;
      const VirtualMemoryAddress a = sp + static_cast<u32>(i * 4);
      if (!CPU::SafeReadMemoryWord(a, &word))
        break;
      if (word >= 0x80000000u && word < 0x80400000u && (word & 3u) == 0)
      {
        QJsonObject row;
        row["kind"] = QStringLiteral("stack_word");
        row["sp_offset"] = i * 4;
        row["value"] = QString::fromStdString(fmt::format("0x{:08x}", word));
        frames.append(std::move(row));
      }
    }
    QJsonObject o;
    o["has_current_stack"] = true;
    o["frames"] = frames;
    return o;
  }

  if (name == QStringLiteral("symbols_list"))
  {
    int offset = args.value(QStringLiteral("offset")).toInt(0);
    int limit = args.value(QStringLiteral("limit")).toInt(1000);
    if (offset < 0 || limit <= 0 || limit > 100000)
      throw std::runtime_error("invalid offset/limit");
    std::lock_guard<std::mutex> lock(s_symbols_mutex);
    QJsonArray entries;
    const int n = static_cast<int>(s_symbols.size());
    for (int i = offset; i < n && i < offset + limit; i++)
    {
      QJsonObject e;
      e["address"] = QString::fromStdString(fmt::format("0x{:08x}", s_symbols[static_cast<size_t>(i)].first));
      e["name"] = QString::fromStdString(s_symbols[static_cast<size_t>(i)].second);
      entries.append(std::move(e));
    }
    QJsonObject o;
    o["total"] = n;
    o["offset"] = offset;
    o["limit"] = limit;
    o["symbols"] = entries;
    return o;
  }

  if (name == QStringLiteral("symbols_clear"))
  {
    SymbolsClear();
    QJsonObject o;
    o["cleared"] = true;
    return o;
  }

  if (name == QStringLiteral("symbols_import"))
  {
    const QString body = args.value(QStringLiteral("text")).toString();
    size_t imported = 0;
    for (const QString& line : body.split('\n'))
    {
      const QString t = line.trimmed();
      if (t.isEmpty())
        continue;
      const qsizetype sp = t.indexOf(' ');
      if (sp <= 0)
        continue;
      const auto addr = ParseU32Address(t.left(static_cast<int>(sp)));
      if (!addr)
        continue;
      SymbolsInsert(addr.value(), t.mid(sp + 1).trimmed().toStdString());
      imported++;
    }
    QJsonObject o;
    o["imported"] = static_cast<qint64>(imported);
    return o;
  }

  if (name == QStringLiteral("symbols_resolve_address"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    if (!addr)
      throw std::runtime_error("invalid address");
    std::lock_guard<std::mutex> lock(s_symbols_mutex);
    const auto sym = SymbolsResolveAddressLocked(addr.value());
    QJsonObject o;
    o["address"] = QString::fromStdString(fmt::format("0x{:08x}", addr.value()));
    if (!sym)
    {
      o["symbol"] = QJsonValue::Null;
      o["symbol_base"] = QJsonValue::Null;
      o["offset"] = QJsonValue::Null;
    }
    else
    {
      o["symbol"] = QString::fromStdString(sym->second);
      o["symbol_base"] = QString::fromStdString(fmt::format("0x{:08x}", sym->first));
      o["offset"] = static_cast<qint64>(addr.value() - sym->first);
    }
    return o;
  }

  if (name == QStringLiteral("symbols_resolve_name"))
  {
    const QString name_q = args.value(QStringLiteral("name")).toString();
    const bool exact = args.value(QStringLiteral("exact")).toBool(true);
    QJsonArray matches;
    std::lock_guard<std::mutex> lock(s_symbols_mutex);
    for (const auto& pr : s_symbols)
    {
      const QString sym = QString::fromStdString(pr.second);
      const bool hit = exact ? (sym == name_q) : sym.contains(name_q);
      if (hit)
      {
        QJsonObject m;
        m["address"] = QString::fromStdString(fmt::format("0x{:08x}", pr.first));
        m["name"] = sym;
        matches.append(std::move(m));
      }
    }
    QJsonObject o;
    o["name"] = name_q;
    o["exact"] = exact;
    o["matches"] = matches;
    return o;
  }

  if (name == QStringLiteral("watchpoint_add"))
  {
    const QString type_str = args.value(QStringLiteral("type")).toString();
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    if (!addr)
      throw std::runtime_error("invalid address");
    const int size_arg = args.value(QStringLiteral("size")).toInt(1);
    if (size_arg <= 0 || size_arg > 4096)
      throw std::runtime_error("size must be 1..4096");

    std::vector<std::pair<CPU::BreakpointType, QString>> types;
    if (type_str == QStringLiteral("read"))
      types.emplace_back(CPU::BreakpointType::Read, QStringLiteral("read"));
    else if (type_str == QStringLiteral("write"))
      types.emplace_back(CPU::BreakpointType::Write, QStringLiteral("write"));
    else if (type_str == QStringLiteral("access"))
    {
      types.emplace_back(CPU::BreakpointType::Read, QStringLiteral("read"));
      types.emplace_back(CPU::BreakpointType::Write, QStringLiteral("write"));
    }
    else
    {
      throw std::runtime_error("type must be read/write/access");
    }

    QJsonArray ids;
    const VirtualMemoryAddress a = addr.value();
    std::vector<std::pair<CPU::BreakpointType, VirtualMemoryAddress>> installed;
    installed.reserve(static_cast<size_t>(size_arg) * types.size());
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4530) // /EHsc may be off for Qt targets; rollback still needs catch-all cleanup
#endif
    try
    {
      for (const auto& pr : types)
      {
        const std::string wid = AllocateId("wp");
        ids.append(QString::fromStdString(wid));
        for (int offset = 0; offset < size_arg; offset++)
        {
          const VirtualMemoryAddress watch_addr = a + static_cast<u32>(offset);
          if (!CPU::AddBreakpointWithCallback(pr.first, watch_addr, &McpWatchpointCallback))
            throw std::runtime_error("failed to add watchpoint (duplicate address/type?)");
          installed.emplace_back(pr.first, watch_addr);
          {
            std::lock_guard<std::mutex> lock(s_watch_cb_mutex);
            s_watch_cb_registry[WatchKey(pr.first, watch_addr)] =
              WatchCallbackInfo{wid, pr.second.toStdString(), a, static_cast<u32>(size_arg)};
          }
        }
      }
    }
    catch (...)
    {
      for (const auto& pr : installed)
        CPU::RemoveBreakpoint(pr.first, pr.second);
      {
        std::lock_guard<std::mutex> lock(s_watch_cb_mutex);
        for (const auto& pr : installed)
          s_watch_cb_registry.erase(WatchKey(pr.first, pr.second));
      }
      throw;
    }
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    QJsonObject o;
    o["address"] = QString::fromStdString(fmt::format("0x{:08x}", a));
    o["size"] = size_arg;
    o["type"] = type_str;
    o["ids"] = ids;
    o["installed_breakpoints"] = static_cast<int>(installed.size());
    o["breakpoint_granularity"] = QStringLiteral("byte-address");
    return o;
  }

  if (name == QStringLiteral("watchpoint_remove"))
  {
    if (args.contains(QStringLiteral("id")))
    {
      const std::string id = args.value(QStringLiteral("id")).toString().toStdString();
      bool removed = false;
      std::lock_guard<std::mutex> lock(s_watch_cb_mutex);
      for (auto it = s_watch_cb_registry.begin(); it != s_watch_cb_registry.end();)
      {
        if (it->second.id == id)
        {
          const VirtualMemoryAddress addr = static_cast<u32>(it->first >> 8);
          const auto t = static_cast<CPU::BreakpointType>(it->first & 0xFF);
          removed = CPU::RemoveBreakpoint(t, addr) || removed;
          it = s_watch_cb_registry.erase(it);
        }
        else
        {
          ++it;
        }
      }
      if (!removed)
        throw std::runtime_error("watchpoint id not found");
      QJsonObject o;
      o["removed"] = true;
      o["id"] = QString::fromStdString(id);
      return o;
    }
    if (args.contains(QStringLiteral("address")))
    {
      const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
      if (!addr)
        throw std::runtime_error("invalid address");
      const VirtualMemoryAddress a = addr.value();
      std::vector<std::pair<CPU::BreakpointType, VirtualMemoryAddress>> to_remove;
      bool any = false;
      {
        std::lock_guard<std::mutex> lock(s_watch_cb_mutex);
        for (const auto& kv : s_watch_cb_registry)
        {
          if (kv.second.base_address == a || static_cast<VirtualMemoryAddress>(kv.first >> 8) == a)
          {
            const VirtualMemoryAddress watch_addr = static_cast<u32>(kv.first >> 8);
            const auto t = static_cast<CPU::BreakpointType>(kv.first & 0xFF);
            to_remove.emplace_back(t, watch_addr);
          }
        }
        for (const auto& pr : to_remove)
          s_watch_cb_registry.erase(WatchKey(pr.first, pr.second));
      }
      for (const auto& pr : to_remove)
        any = CPU::RemoveBreakpoint(pr.first, pr.second) || any;
      QJsonObject o;
      o["removed"] = any;
      o["removed_breakpoints"] = static_cast<int>(to_remove.size());
      return o;
    }
    throw std::runtime_error("id or address required");
  }

  if (name == QStringLiteral("watchpoint_read"))
  {
    int limit = args.value(QStringLiteral("limit")).toInt(50);
    const bool clear = args.value(QStringLiteral("clear")).toBool(false);
    if (limit <= 0)
      limit = 50;
    QJsonArray hits;
    {
      std::lock_guard<std::mutex> lock(s_watch_mutex);
      const size_t start =
        s_watch_hits.size() > static_cast<size_t>(limit) ? s_watch_hits.size() - static_cast<size_t>(limit) : 0;
      for (size_t i = start; i < s_watch_hits.size(); i++)
        hits.append(s_watch_hits[i]);
      if (clear)
        s_watch_hits.clear();
    }
    QJsonObject o;
    o["count"] = hits.size();
    o["hits"] = hits;
    return o;
  }

  if (name == QStringLiteral("watchpoint_wait"))
  {
    int timeout_ms = args.value(QStringLiteral("timeout_ms")).toInt(5000);
    int poll_ms = args.value(QStringLiteral("poll_ms")).toInt(50);
    int min_hits = args.value(QStringLiteral("min_hits")).toInt(1);
    const bool clear_before = args.value(QStringLiteral("clear_before")).toBool(false);
    const bool clear_after = args.value(QStringLiteral("clear_after")).toBool(false);
    if (poll_ms <= 0)
      poll_ms = 10;
    if (min_hits <= 0)
      min_hits = 1;
    if (clear_before)
    {
      std::lock_guard<std::mutex> lock(s_watch_mutex);
      s_watch_hits.clear();
    }
    const auto start = std::chrono::steady_clock::now();
    while (true)
    {
      size_t n = 0;
      {
        std::lock_guard<std::mutex> lock(s_watch_mutex);
        n = s_watch_hits.size();
      }
      if (static_cast<int>(n) >= min_hits)
        break;
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                   start)
                             .count();
      if (elapsed >= timeout_ms)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
    }
    QJsonArray hits;
    qint64 elapsed_ms = 0;
    {
      std::lock_guard<std::mutex> lock(s_watch_mutex);
      for (const QJsonObject& h : s_watch_hits)
        hits.append(h);
      if (clear_after)
        s_watch_hits.clear();
      elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                     .count();
    }
    QJsonObject o;
    o["timed_out"] = (hits.size() < min_hits);
    o["elapsed_ms"] = elapsed_ms;
    o["count"] = hits.size();
    o["hits"] = hits;
    return o;
  }

  if (name == QStringLiteral("trace_start"))
  {
    int capacity = args.value(QStringLiteral("capacity")).toInt(2048);
    if (capacity < 32)
      capacity = 32;
    if (capacity > 100000)
      capacity = 100000;
    const bool clear = args.value(QStringLiteral("clear")).toBool(true);
    std::lock_guard<std::mutex> lock(s_trace_mutex);
    s_trace_enabled = true;
    s_trace_capacity = static_cast<size_t>(capacity);
    if (clear)
    {
      s_trace_events.clear();
      s_trace_seq = 0;
    }
    AppendTraceEventLocked(QStringLiteral("trace_start"), QJsonObject{{QStringLiteral("capacity"), qint64(capacity)}});
    QJsonObject o;
    o["enabled"] = true;
    o["capacity"] = static_cast<qint64>(s_trace_capacity);
    o["size"] = static_cast<qint64>(s_trace_events.size());
    return o;
  }

  if (name == QStringLiteral("trace_stop"))
  {
    std::lock_guard<std::mutex> lock(s_trace_mutex);
    AppendTraceEventLocked(QStringLiteral("trace_stop"), {});
    s_trace_enabled = false;
    QJsonObject o;
    o["enabled"] = false;
    o["capacity"] = static_cast<qint64>(s_trace_capacity);
    o["size"] = static_cast<qint64>(s_trace_events.size());
    return o;
  }

  if (name == QStringLiteral("trace_read"))
  {
    int limit = args.value(QStringLiteral("limit")).toInt(100);
    const bool clear = args.value(QStringLiteral("clear")).toBool(false);
    if (limit <= 0)
      limit = 100;
    QJsonArray events;
    bool enabled = false;
    size_t cap = 0;
    {
      std::lock_guard<std::mutex> lock(s_trace_mutex);
      enabled = s_trace_enabled;
      cap = s_trace_capacity;
      const size_t start =
        s_trace_events.size() > static_cast<size_t>(limit) ? s_trace_events.size() - static_cast<size_t>(limit) : 0;
      for (size_t i = start; i < s_trace_events.size(); i++)
        events.append(s_trace_events[i]);
      if (clear)
        s_trace_events.clear();
    }
    QJsonObject o;
    o["enabled"] = enabled;
    o["capacity"] = static_cast<qint64>(cap);
    o["count"] = events.size();
    o["events"] = events;
    return o;
  }

  if (name == QStringLiteral("savestate_list"))
  {
    const std::string serial = System::GetGameSerial();
    const bool include_checksum = args.value(QStringLiteral("include_checksum")).toBool(true);
    const bool include_extended = args.value(QStringLiteral("include_extended")).toBool(true);
    auto fill_slot = [&](QJsonObject& s, const std::optional<SaveStateInfo>& info) {
      if (!info)
      {
        s["exists"] = false;
        return;
      }
      s["exists"] = true;
      s["path"] = QString::fromStdString(info->path);
      s["timestamp"] = static_cast<qint64>(info->timestamp);
      s["scope"] = info->global ? QStringLiteral("global") : QStringLiteral("game");
      FILESYSTEM_STAT_DATA sd{};
      if (FileSystem::StatFile(info->path.c_str(), &sd))
        s["file_size"] = static_cast<qint64>(sd.Size);
      if (include_extended)
      {
        Error ext_error;
        if (std::optional<ExtendedSaveStateInfo> ext = System::GetExtendedSaveStateInfo(info->path.c_str(), &ext_error))
        {
          s["title"] = QString::fromStdString(ext->title);
          s["serial"] = QString::fromStdString(ext->serial);
          s["media_path"] = QString::fromStdString(ext->media_path);
        }
      }
      if (include_checksum)
      {
        Error read_error;
        if (const auto data = FileSystem::ReadBinaryFile(info->path.c_str(), &read_error))
        {
          const auto digest = SHA256Digest::GetDigest(data->cspan());
          s["sha256"] = QString::fromStdString(SHA256Digest::DigestToString(digest));
        }
      }
    };

    QJsonArray slots;
    for (int ui_slot = 0; ui_slot < 10; ui_slot++)
    {
      const s32 duck_slot = static_cast<s32>(ui_slot + 1);
      QJsonObject s;
      s["slot"] = ui_slot;
      s["duckstation_slot"] = duck_slot;
      s["global"] = false;
      if (!serial.empty())
        fill_slot(s, System::GetSaveStateInfo(serial, duck_slot));
      else
        s["exists"] = false;
      slots.append(std::move(s));
    }
    QJsonArray global_slots;
    for (int ui_slot = 0; ui_slot < 10; ui_slot++)
    {
      const s32 duck_slot = static_cast<s32>(ui_slot + 1);
      QJsonObject s;
      s["slot"] = ui_slot;
      s["duckstation_slot"] = duck_slot;
      s["global"] = true;
      fill_slot(s, System::GetSaveStateInfo(std::string_view(), duck_slot));
      global_slots.append(std::move(s));
    }
    QJsonObject o;
    o["game_serial"] = QString::fromStdString(serial);
    o["include_checksum"] = include_checksum;
    o["include_extended"] = include_extended;
    o["slots"] = slots;
    o["global_slots"] = global_slots;
    return o;
  }

  if (name == QStringLiteral("savestate_save"))
  {
    const bool global = args.value(QStringLiteral("global")).toBool(false);
    if (args.contains(QStringLiteral("slot")))
    {
      const int slot_arg = args.value(QStringLiteral("slot")).toInt();
      const s32 duck = NormalizeSaveSlot(slot_arg);
      if (duck < 1 || duck > System::PER_GAME_SAVE_STATE_SLOTS)
        throw std::runtime_error("slot must be 0..8 (maps to 1..9) or 1..10");
      System::SaveStateToSlot(global, duck);
      QJsonObject o;
      o["ok"] = true;
      o["slot"] = slot_arg;
      o["global"] = global;
      return o;
    }
    if (args.contains(QStringLiteral("name")))
    {
      std::string stem = args.value(QStringLiteral("name")).toString().toStdString();
      Path::SanitizeFileName(&stem);
      const std::string path = Path::Combine(EmuFolders::SaveStates, fmt::format("{}.sav", stem));
      Error save_error;
      if (!System::SaveState(path, &save_error, g_settings.create_save_state_backups, false))
        throw std::runtime_error(save_error.GetDescription());
      QJsonObject o;
      o["ok"] = true;
      o["name"] = QString::fromStdString(stem);
      o["filepath"] = QString::fromStdString(path);
      return o;
    }
    throw std::runtime_error("slot or name required");
  }

  if (name == QStringLiteral("savestate_load"))
  {
    const bool global = args.value(QStringLiteral("global")).toBool(false);
    if (args.contains(QStringLiteral("slot")))
    {
      const int slot_arg = args.value(QStringLiteral("slot")).toInt();
      const s32 duck = NormalizeSaveSlot(slot_arg);
      if (duck < 1)
        throw std::runtime_error("invalid slot");
      System::LoadStateFromSlot(global, duck);
      QJsonObject o;
      o["ok"] = true;
      o["slot"] = slot_arg;
      o["global"] = global;
      return o;
    }
    if (args.contains(QStringLiteral("name")))
    {
      std::string stem = args.value(QStringLiteral("name")).toString().toStdString();
      Path::SanitizeFileName(&stem);
      const std::string path = Path::Combine(EmuFolders::SaveStates, fmt::format("{}.sav", stem));
      Error load_error;
      const auto r = System::LoadState(path.c_str(), &load_error, true, false);
      if (!r.has_value() || !r.value())
        throw std::runtime_error(load_error.GetDescription());
      QJsonObject o;
      o["ok"] = true;
      o["name"] = QString::fromStdString(stem);
      return o;
    }
    throw std::runtime_error("slot or name required");
  }

  if (name == QStringLiteral("savestate_delete"))
  {
    const bool global = args.value(QStringLiteral("global")).toBool(false);
    if (args.contains(QStringLiteral("slot")))
    {
      const int slot_arg = args.value(QStringLiteral("slot")).toInt();
      const s32 duck = NormalizeSaveSlot(slot_arg);
      if (duck < 1)
        throw std::runtime_error("invalid slot");
      const std::string path =
        global ? System::GetGlobalSaveStatePath(duck) : System::GetGameSaveStatePath(System::GetGameSerial(), duck);
      Error del_error;
      const bool ok = FileSystem::DeleteFile(path.c_str(), &del_error);
      QJsonObject o;
      o["ok"] = ok;
      o["slot"] = slot_arg;
      o["global"] = global;
      return o;
    }
    if (args.contains(QStringLiteral("name")))
    {
      std::string stem = args.value(QStringLiteral("name")).toString().toStdString();
      Path::SanitizeFileName(&stem);
      const std::string path = Path::Combine(EmuFolders::SaveStates, fmt::format("{}.sav", stem));
      Error del_error;
      const bool ok = FileSystem::DeleteFile(path.c_str(), &del_error);
      QJsonObject o;
      o["ok"] = ok;
      o["name"] = QString::fromStdString(stem);
      return o;
    }
    throw std::runtime_error("slot or name required");
  }

  if (name == QStringLiteral("memory_freeze_add"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    const int width = args.value(QStringLiteral("width")).toInt();
    if (!addr || (width != 1 && width != 2 && width != 4))
      throw std::runtime_error("address/width invalid");
    const auto val = ParseU32Address(args.value(QStringLiteral("value_hex")).toString());
    if (!val)
      throw std::runtime_error("invalid value_hex");
    bool little_endian = true;
    if (args.contains(QStringLiteral("endian")))
    {
      const QString e = args.value(QStringLiteral("endian")).toString().toLower();
      if (e == QStringLiteral("be"))
        little_endian = false;
      else if (e != QStringLiteral("le"))
        throw std::runtime_error("endian must be le or be");
    }
    u8 bytes[4]{};
    LogicalToBytes(val.value(), static_cast<u8>(width), little_endian, bytes);
    EnsureFreezeListRegistered();
    const std::string desc = fmt::format("mcp-freeze:{:08x}:{}", addr.value(), width);
    s_mcp_freeze_list.RemoveEntryByDescription(desc.c_str());
    MemoryWatchList::Entry e{};
    e.description = desc;
    e.address = addr.value();
    e.size = WidthToAccessSize(width);
    e.is_signed = false;
    e.display_type = MemoryWatchList::DisplayType::Hex;
    e.freeze = true;
    e.big_endian = !little_endian;
    u32 v = 0;
    std::memcpy(&v, bytes, static_cast<size_t>(width));
    e.value = v;
    e.previous_value = v;
    e.original_value = v;
    if (!s_mcp_freeze_list.AddEntry(std::move(e), true, true))
      throw std::runtime_error("failed to add freeze");
    QJsonObject o;
    o["ok"] = true;
    o["address"] = QString::fromStdString(fmt::format("0x{:08x}", addr.value()));
    o["width"] = width;
    o["data_hex"] = HexBytes(bytes, static_cast<size_t>(width));
    return o;
  }

  if (name == QStringLiteral("memory_freeze_remove"))
  {
    const auto addr = ParseU32Address(args.value(QStringLiteral("address")).toString());
    const int width = args.value(QStringLiteral("width")).toInt();
    if (!addr || (width != 1 && width != 2 && width != 4))
      throw std::runtime_error("address/width invalid");
    const std::string desc = fmt::format("mcp-freeze:{:08x}:{}", addr.value(), width);
    const bool removed = s_mcp_freeze_list.RemoveEntryByDescription(desc.c_str());
    QJsonObject o;
    o["removed"] = removed;
    o["address"] = QString::fromStdString(fmt::format("0x{:08x}", addr.value()));
    o["width"] = width;
    return o;
  }

  if (name == QStringLiteral("memory_freeze_list"))
  {
    QJsonArray arr;
    const u32 n = s_mcp_freeze_list.GetEntryCount();
    for (u32 i = 0; i < n; i++)
    {
      const MemoryWatchList::Entry ent = s_mcp_freeze_list.GetEntry(i);
      if (ent.description.compare(0, 11, "mcp-freeze:") != 0)
        continue;
      const int w = (ent.size == MemoryAccessSize::Byte) ? 1 : (ent.size == MemoryAccessSize::HalfWord) ? 2 : 4;
      u8 bytes[4]{};
      std::memcpy(bytes, &ent.value, static_cast<size_t>(w));
      QJsonObject row;
      row["address"] = QString::fromStdString(fmt::format("0x{:08x}", ent.address));
      row["width"] = w;
      row["data_hex"] = HexBytes(bytes, static_cast<size_t>(w));
      arr.append(std::move(row));
    }
    QJsonObject o;
    o["freezes"] = arr;
    o["count"] = arr.size();
    return o;
  }

  if (name == QStringLiteral("memory_freeze_clear"))
  {
    u32 removed = 0;
    for (;;)
    {
      const u32 n = s_mcp_freeze_list.GetEntryCount();
      bool any = false;
      for (u32 i = 0; i < n; i++)
      {
        const MemoryWatchList::Entry ent = s_mcp_freeze_list.GetEntry(i);
        if (ent.description.compare(0, 11, "mcp-freeze:") == 0)
        {
          s_mcp_freeze_list.RemoveEntry(i);
          removed++;
          any = true;
          break;
        }
      }
      if (!any)
        break;
    }
    QJsonObject o;
    o["cleared"] = true;
    o["count"] = static_cast<int>(removed);
    return o;
  }

  throw std::runtime_error("unknown tool");
}

class DuckStationMcpServer final : public QObject
{
public:
  explicit DuckStationMcpServer(MainWindow* parent) : QObject(parent)
  {
    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &DuckStationMcpServer::onNewConnection);
  }

  void syncFromSettings()
  {
    const bool want = g_settings.enable_mcp_server;
    const u16 port = g_settings.mcp_server_port;
    if (!want)
    {
      stopListening();
      return;
    }
    if (m_server->isListening() && m_listen_port == port)
      return;

    stopListening();
    if (!m_server->listen(QHostAddress::LocalHost, port))
    {
      ERROR_LOG("MCP server failed to listen on 127.0.0.1:{}: {}", port,
                m_server->errorString().toStdString());
      return;
    }
    m_listen_port = port;
    RegisterMcpLogSink();
    INFO_LOG("MCP server listening on 127.0.0.1:{} (JSON-RPC line protocol)", port);
  }

  void stopListening()
  {
    if (m_server->isListening())
      m_server->close();
    m_listen_port = 0;
    for (QTcpSocket* s : m_clients)
      s->deleteLater();
    m_clients.clear();
    m_buffers.clear();
    UnregisterMcpLogSink();
  }

  bool hasClients() const
  {
    return !m_clients.isEmpty();
  }

private:
  void onNewConnection()
  {
    while (QTcpSocket* s = m_server->nextPendingConnection())
    {
      m_clients.append(s);
      m_buffers.insert(s, QByteArray());
      connect(s, &QTcpSocket::readyRead, this, &DuckStationMcpServer::onClientReadyRead);
      connect(s, &QTcpSocket::disconnected, this, &DuckStationMcpServer::onClientDisconnected);
    }
  }

  void onClientDisconnected()
  {
    auto* s = qobject_cast<QTcpSocket*>(sender());
    if (!s)
      return;
    m_buffers.remove(s);
    m_clients.removeAll(s);
    s->deleteLater();
  }

  void onClientReadyRead()
  {
    auto* s = qobject_cast<QTcpSocket*>(sender());
    if (!s)
      return;

    QByteArray& buf = m_buffers[s];
    buf.append(s->readAll());
    while (true)
    {
      const qsizetype nl = buf.indexOf('\n');
      if (nl < 0)
        break;
      QByteArray line = buf.left(static_cast<int>(nl));
      buf.remove(0, static_cast<int>(nl) + 1);
      line = line.trimmed();
      if (line.isEmpty())
        continue;

      QJsonParseError perr{};
      const QJsonDocument doc = QJsonDocument::fromJson(line, &perr);
      if (perr.error != QJsonParseError::NoError || !doc.isObject())
      {
        const QJsonObject err =
          JsonRpcError(QJsonValue(), kJsonRpcInvalidRequest, QStringLiteral("parse error: %1").arg(perr.errorString()));
        writeJsonLine(s, err);
        continue;
      }

      const QJsonObject req = doc.object();
      if (!req.contains(QStringLiteral("id")))
      {
        const QString m = req.value(QStringLiteral("method")).toString();
        if (m.startsWith(QStringLiteral("notifications/")))
          continue;
        continue;
      }

      const QJsonObject response = ProcessRequest(req);
      writeJsonLine(s, response);
    }
  }

  static void writeJsonLine(QTcpSocket* s, const QJsonObject& o)
  {
    const QByteArray data = QJsonDocument(o).toJson(QJsonDocument::Compact);
    s->write(data);
    s->write("\n", 1);
    s->flush();
  }

  QTcpServer* m_server = nullptr;
  u16 m_listen_port = 0;
  QList<QTcpSocket*> m_clients;
  QHash<QTcpSocket*, QByteArray> m_buffers;
};

static DuckStationMcpServer* s_mcp = nullptr;

} // namespace

void QtMcpServerInitialize(MainWindow* main_window)
{
  if (!s_mcp)
    s_mcp = new DuckStationMcpServer(main_window);
  s_mcp->syncFromSettings();
}

void QtMcpServerSyncFromSettings()
{
  if (s_mcp)
    s_mcp->syncFromSettings();
}

bool QtMcpServerHasClients()
{
  return s_mcp && s_mcp->hasClients();
}

#endif // __ANDROID__
