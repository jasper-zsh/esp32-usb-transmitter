#pragma once

#include "sdkconfig.h"

#if defined(CONFIG_USBTX_BOARD_ZERO)
#include "board_zero.h"
#else
#include "board_geek.h"
#endif
