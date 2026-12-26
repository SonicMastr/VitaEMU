#include "common/crash_report.h"

#ifdef _WIN32
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#endif

namespace vitaemu {

#ifdef _WIN32
namespace {
template <typename... Args>
void add(std::string& to, const char* format, Args... args) {
    char line[600];
    std::snprintf(line, sizeof line, format, args...);
    to += line;
}

const char* after_path(const char* name) {
    const char* last = std::strrchr(name, '\\');
    return last ? last + 1 : name;
}

LONG WINAPI on_crash(EXCEPTION_POINTERS* info) {
    static std::mutex one;  // another thread that dies meanwhile waits here until the program is gone
    one.lock();
    std::fputs(crash_report(info).c_str(), stderr);
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void report_crashes() { SetUnhandledExceptionFilter(on_crash); }

std::string crash_report(void* exception) {
    const auto& info = *static_cast<const EXCEPTION_POINTERS*>(exception);
    const EXCEPTION_RECORD& e = *info.ExceptionRecord;
    std::string out;
    add(out, "the emulator itself failed: exception %08lx at %p", e.ExceptionCode, e.ExceptionAddress);
    if (e.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e.NumberParameters >= 2)
        add(out, ", %s %p", e.ExceptionInformation[0] == 1 ? "writing" : e.ExceptionInformation[0] == 8 ? "running" : "reading",
            reinterpret_cast<void*>(e.ExceptionInformation[1]));
    add(out, ", thread %lu. It was in:\n", GetCurrentThreadId());
    const auto registers = [&] {
        const CONTEXT& c = *info.ContextRecord;
        const std::pair<const char*, DWORD64> all[] = {{"rax", c.Rax}, {"rbx", c.Rbx}, {"rcx", c.Rcx}, {"rdx", c.Rdx}, {"rsi", c.Rsi}, {"rdi", c.Rdi}, {"rbp", c.Rbp}, {"rsp", c.Rsp},
                                                       {"r8", c.R8},   {"r9", c.R9},   {"r10", c.R10}, {"r11", c.R11}, {"r12", c.R12}, {"r13", c.R13}, {"r14", c.R14}, {"r15", c.R15}};
        for (std::size_t n = 0; n < std::size(all); n++)
            add(out, "%s%s %016llx", n % 4 ? ", " : n ? "\n  " : "  ", all[n].first, all[n].second);
        // An instruction that cannot fail like that means that the processor itself is at fault.
        unsigned char code[16];
        SIZE_T read = 0;
        ReadProcessMemory(GetCurrentProcess(), e.ExceptionAddress, code, sizeof code, &read);
        out += "\n  the code there:";
        for (std::size_t n = 0; n < read; n++)
            add(out, " %02x", code[n]);
        out += '\n';
        MEMORY_BASIC_INFORMATION there{};
        if (e.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e.NumberParameters >= 2 && VirtualQuery(reinterpret_cast<void*>(e.ExceptionInformation[1]), &there, sizeof there))
            add(out, "  the memory there: %s, protection %lx, %llx bytes from %p, reserved from %p\n",
                there.State == MEM_COMMIT ? "in use" : there.State == MEM_RESERVE ? "only reserved" : "free", there.Protect, static_cast<unsigned long long>(there.RegionSize), there.BaseAddress,
                there.AllocationBase);
    };

    const HANDLE process = GetCurrentProcess();
    static const bool ready = [&] {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS);
        char folder[MAX_PATH] = ".";  // where the program is, and so its names
        if (const DWORD length = GetModuleFileNameA(nullptr, folder, MAX_PATH); length && length < MAX_PATH)
            if (char* const last = std::strrchr(folder, '\\'))
                *last = 0;
        return SymInitialize(process, folder, TRUE) != FALSE;
    }();
    if (!ready) {
        out += "  (unknown)\n";
        registers();
        return out;
    }
    CONTEXT at = *info.ContextRecord;
    STACKFRAME64 frame{};
    frame.AddrPC = {at.Rip, 0, AddrModeFlat};
    frame.AddrFrame = {at.Rbp, 0, AddrModeFlat};
    frame.AddrStack = {at.Rsp, 0, AddrModeFlat};
    constexpr int kMost = 40;
    for (int n = 0; n < kMost; n++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &frame, &at, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
            !frame.AddrPC.Offset)
            break;
        // Every address but the first is where a call returns to, which can be the next line or even the next function.
        const DWORD64 address = frame.AddrPC.Offset - (n ? 1 : 0);
        IMAGEHLP_MODULE64 module{};
        module.SizeOfStruct = sizeof module;
        if (!SymGetModuleInfo64(process, address, &module)) {
            add(out, "  %016llx, which is translated code\n", frame.AddrPC.Offset);
            break;  // it keeps no record of who called it
        }
        alignas(SYMBOL_INFO) char room[sizeof(SYMBOL_INFO) + 400];
        auto& symbol = *reinterpret_cast<SYMBOL_INFO*>(room);
        symbol = {};
        symbol.SizeOfStruct = sizeof symbol;
        symbol.MaxNameLen = 399;
        DWORD64 within = 0;
        DWORD column = 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof line;
        add(out, "  %s+%llx", after_path(module.ImageName), frame.AddrPC.Offset - module.BaseOfImage);
        if (SymFromAddr(process, address, &within, &symbol))
            add(out, " %s", symbol.Name);
        if (SymGetLineFromAddr64(process, address, &column, &line))
            add(out, " (%s:%lu)", after_path(line.FileName), line.LineNumber);
        out += '\n';
    }
    registers();
    return out;
}
#else
void report_crashes() {}
std::string crash_report(void*) { return {}; }
#endif

}  // namespace vitaemu
