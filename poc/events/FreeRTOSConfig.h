/* FreeRTOS with SEGGER SystemView, on core 0 of the MCXN947 at 12 MHz. */
#pragma once
#include "../rtos/FreeRTOSConfig.h"
#undef configSUPPORT_STATIC_ALLOCATION
#define configSUPPORT_STATIC_ALLOCATION 1
#define INCLUDE_xTaskGetIdleTaskHandle 1
#define INCLUDE_pxTaskGetStackStart 1
#ifndef __ASSEMBLER__
#include "SEGGER_SYSVIEW_FreeRTOS.h"
#endif
