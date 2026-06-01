// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "cpu_exception_report.h"
#include "cpu_core_private.h"
#include "cpu_disasm.h"

#include "common/log.h"
#include "common/small_string.h"

#include <array>
#include <string_view>

LOG_CHANNEL(PS1Exception);

namespace Host {
void ReportGameException(u32 pc, std::string_view exception_name, std::string_view report);
}

namespace CPU {
namespace {

constexpr std::array<const char*, static_cast<size_t>(Reg::count)> s_register_names = {{
  "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "s0",
  "s1",   "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra", "hi", "lo",
}};

const char* GetExceptionCodeName(Exception exception)
{
  switch (exception)
  {
    case Exception::INT:
      return "INT";
    case Exception::MOD:
      return "MOD";
    case Exception::TLBL:
      return "TLBL";
    case Exception::TLBS:
      return "TLBS";
    case Exception::AdEL:
      return "AdEL";
    case Exception::AdES:
      return "AdES";
    case Exception::IBE:
      return "IBE";
    case Exception::DBE:
      return "DBE";
    case Exception::Syscall:
      return "Syscall";
    case Exception::BP:
      return "BP";
    case Exception::RI:
      return "RI";
    case Exception::CpU:
      return "CpU";
    case Exception::Ov:
      return "Ov";
    default:
      return "Unknown";
  }
}

const char* GetExceptionDisplayName(Exception exception)
{
  switch (exception)
  {
    case Exception::INT:
      return "Interrupt";
    case Exception::MOD:
      return "TLB Modification";
    case Exception::TLBL:
      return "TLB Load/Fetch";
    case Exception::TLBS:
      return "TLB Store";
    case Exception::AdEL:
      return "Address Error Load/Fetch";
    case Exception::AdES:
      return "Address Error Store";
    case Exception::IBE:
      return "Instruction Bus Error";
    case Exception::DBE:
      return "Data Bus Error";
    case Exception::Syscall:
      return "System Call";
    case Exception::BP:
      return "Breakpoint";
    case Exception::RI:
      return "Reserved Instruction";
    case Exception::CpU:
      return "Coprocessor Unusable";
    case Exception::Ov:
      return "Arithmetic Overflow";
    default:
      return "Unknown Exception";
  }
}

bool ShouldLogException(Exception exception)
{
  return exception != Exception::INT && exception != Exception::Syscall && exception != Exception::BP;
}

u32 GetReportPC(Exception exception, u32 epc)
{
  if ((exception == Exception::IBE || exception == Exception::AdEL) && g_state.cop0_regs.BadVaddr == epc)
    return epc;

  return g_state.current_instruction_pc;
}

void AppendDisassembly(SmallStringBase& report, u32 pc, u32 fallback_bits)
{
  u32 instruction_bits = fallback_bits;
  bool has_instruction = SafeReadInstruction(pc, &instruction_bits);
  if (!has_instruction && pc == g_state.current_instruction_pc)
  {
    instruction_bits = fallback_bits;
    has_instruction = true;
  }

  if (!has_instruction)
  {
    report.append_format("Disassembly:\n> {:08X}: <unreadable>\n\n", pc);
    report.append("Instruction: <unreadable>\n\n");
    return;
  }

  SmallString disasm;
  DisassembleInstruction(&disasm, pc, instruction_bits);

  report.append_format("Disassembly:\n> {:08X}: {}\n\n", pc, disasm.c_str());
  report.append_format("Instruction: 0x{:08X}\n\n", instruction_bits);
}

void AppendRegisters(SmallStringBase& report)
{
  report.append("Registers:\n");
  for (u32 base = 0; base < 32; base += 4)
  {
    report.append("  ");
    for (u32 i = 0; i < 4; i++)
    {
      const u32 index = base + i;
      report.append_format("{}=0x{:08X}", s_register_names[index], g_state.regs.r[index]);
      report.append((i == 3) ? '\n' : ' ');
    }
  }

  report.append_format("  sp=0x{:08X} ra=0x{:08X} hi=0x{:08X} lo=0x{:08X}\n\n", g_state.regs.sp, g_state.regs.ra,
                       g_state.regs.hi, g_state.regs.lo);
}

void AppendStack(SmallStringBase& report)
{
  const u32 stack_base = g_state.regs.sp & ~UINT32_C(3);
  report.append("Stack:\n");

  for (u32 row = 0; row < 4; row++)
  {
    const u32 address = stack_base + (row * 16);
    report.append_format("  {:08X}:", address);

    for (u32 col = 0; col < 4; col++)
    {
      u32 value;
      if (SafeReadMemoryWord(address + (col * sizeof(u32)), &value))
        report.append_format(" {:08X}", value);
      else
        report.append(" ????????");
    }

    report.append('\n');
  }
}

} // namespace

void LogExceptionReport(u32 cause_bits, u32 epc, u32 vector)
{
  const u32 report_cause_bits = (g_state.cop0_regs.cause.bits & ~Cop0Registers::CAUSE::EXCEPTION_WRITE_MASK) |
                                (cause_bits & Cop0Registers::CAUSE::EXCEPTION_WRITE_MASK);
  Cop0Registers::CAUSE cause = {};
  cause.bits = report_cause_bits;

  const Exception exception = cause.Excode;
  if (!ShouldLogException(exception) || !Log::IsLogVisible(Log::Level::Error, Log::Channel::PS1Exception))
    return;

  const u32 final_epc = cause.BD ? (epc - UINT32_C(4)) : epc;
  const u32 pc = GetReportPC(exception, epc);

  SmallString report;
  report.append_format("[PS1 Exception] {} at PC=0x{:08X} EPC=0x{:08X}\n", GetExceptionDisplayName(exception), pc,
                       final_epc);
  AppendDisassembly(report, pc, g_state.current_instruction.bits);
  report.append_format("Cause: {}\n", GetExceptionDisplayName(exception));
  report.append_format("CAUSE=0x{:08X} Excode={} BD={} CE={}\n", report_cause_bits, GetExceptionCodeName(exception),
                       cause.BD ? "true" : "false", cause.CE.GetValue());
  report.append_format("SR=0x{:08X} BadVAddr=0x{:08X} Vector=0x{:08X}\n\n", g_state.cop0_regs.sr.bits,
                       g_state.cop0_regs.BadVaddr, vector);
  AppendRegisters(report);
  AppendStack(report);

  ERROR_COLOR_LOG(StrongRed, "{}", report.c_str());
  Host::ReportGameException(pc, GetExceptionDisplayName(exception), report.c_str());
}

} // namespace CPU
