#pragma once

/*
 * The one place a driver call is made inside __try: a structured exception the driver
 * raises (an access violation, an illegal instruction, a division by zero) is caught here,
 * its code and address kept, and the call returns as if it had failed. The caller then
 * abandons the driver (asio_driver.cpp): code that has faulted once is not called again.
 *
 * C-style on purpose: the function with the __try in it holds no object with a destructor,
 * so that it needs no /EHa. Built only where the compiler has __try (MSVC, clang-cl); with
 * MinGW the call is made unguarded and a fault ends the process, which the crash journal
 * (asio_guard.h) then names at the next launch.
 */

namespace freeaudio::clap_wrapper::standalone::asio
{
using GuardedFunction = long (*)(void *context);

// fn(context), its result; with a structured exception, 0 and crashed set to 1, code and
// address to the exception's
long guardedCall(GuardedFunction fn, void *context, unsigned long *code, void **address, int *crashed);

// false where guardedCall() cannot catch anything (no __try)
bool guardedCallsCatch();
}  // namespace freeaudio::clap_wrapper::standalone::asio
