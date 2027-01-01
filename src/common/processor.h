// Which processor the programs are built for.
#pragma once

namespace vitaemu {

// On a processor without AVX-512, a program of a build with VITAEMU_AVX512 says so and ends before it does anything
// else. That happens by itself; the call, which each program has, is what links it. A normal build checks nothing.
void check_processor();

}  // namespace vitaemu
