#include "asio_seh.h"

#include <windows.h>

namespace freeaudio::clap_wrapper::standalone::asio
{
#ifdef _MSC_VER
namespace
{
int keep(EXCEPTION_POINTERS *info, unsigned long *code, void **address)
{
  *code = info->ExceptionRecord->ExceptionCode;
  *address = info->ExceptionRecord->ExceptionAddress;
  return EXCEPTION_EXECUTE_HANDLER;
}
}  // namespace

long guardedCall(GuardedFunction fn, void *context, unsigned long *code, void **address, int *crashed)
{
  *crashed = 0;
  __try
  {
    return fn(context);
  }
  __except (keep(GetExceptionInformation(), code, address))
  {
    // the frames between here and the fault are gone, their objects not destroyed: what
    // they held leaks with the driver, which is never called again
    *crashed = 1;
    return 0;
  }
}

bool guardedCallsCatch()
{
  return true;
}
#else
long guardedCall(GuardedFunction fn, void *context, unsigned long *code, void **address, int *crashed)
{
  // no __try here (MinGW): a fault in the driver goes to the unhandled exception filter and
  // ends the process; the journal has the operation in flight
  *crashed = 0;
  *code = 0;
  *address = nullptr;
  return fn(context);
}

bool guardedCallsCatch()
{
  return false;
}
#endif
}  // namespace freeaudio::clap_wrapper::standalone::asio
