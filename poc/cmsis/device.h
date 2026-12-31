/* The little that the CMSIS headers need to know about core 0 of the MCXN947. */
#pragma once
typedef enum { NonMaskableInt_IRQn = -14, HardFault_IRQn = -13, MemoryManagement_IRQn = -12, BusFault_IRQn = -11, UsageFault_IRQn = -10,
               SecureFault_IRQn = -9, SVCall_IRQn = -5, DebugMonitor_IRQn = -4, PendSV_IRQn = -2, SysTick_IRQn = -1, First_IRQn = 0 } IRQn_Type;
#define __CM33_REV 0
#define __NVIC_PRIO_BITS 3
#define __Vendor_SysTickConfig 0
#define __VTOR_PRESENT 1
#define __MPU_PRESENT 1
#define __FPU_PRESENT 1
#define __DSP_PRESENT 1
#define __SAUREGION_PRESENT 1
#include "core_cm33.h"
extern uint32_t SystemCoreClock;
