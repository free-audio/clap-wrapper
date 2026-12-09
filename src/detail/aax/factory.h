#pragma once

#include "clap_proxy.h"
#include "detail/os/osutil.h"

namespace CLAPAAX
{

Clap::Library *guarantee_clap();

// Deinitialises and drops the library; the next guarantee_clap() creates it anew.
void release_clap();

}  // namespace CLAPAAX