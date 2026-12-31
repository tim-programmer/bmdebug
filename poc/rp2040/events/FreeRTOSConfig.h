/* FreeRTOS with SEGGER SystemView, on core 0 of an RP2040 at 48 MHz. */
#pragma once
#include "../../rtos/FreeRTOSConfig.h"
#undef configCPU_CLOCK_HZ
#define configCPU_CLOCK_HZ 48000000
#undef configENABLE_FPU
#define configENABLE_FPU 0
#undef portCONFIGURE_TIMER_FOR_RUN_TIME_STATS
#undef portGET_RUN_TIME_COUNTER_VALUE
#define portCONFIGURE_TIMER_FOR_RUN_TIME_STATS()
#define portGET_RUN_TIME_COUNTER_VALUE() (*(volatile unsigned *)0x40054028u)
#define INCLUDE_xTaskGetIdleTaskHandle 1
#define INCLUDE_pxTaskGetStackStart 1
#ifndef __ASSEMBLER__
#include "SEGGER_SYSVIEW_FreeRTOS.h"
#endif
