// Where a program was when it died of a fault: without it a window just closes and nobody knows more.
#pragma once

#include <string>

namespace vitaemu {

// From now on a fault that nobody handles is written to stderr before the program ends, with the same exit status as ever.
void report_crashes();

// What is written. `exception` is Windows' EXCEPTION_POINTERS of the thread that calls.
std::string crash_report(void* exception);

}  // namespace vitaemu
