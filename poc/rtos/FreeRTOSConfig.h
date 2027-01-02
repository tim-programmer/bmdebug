/* FreeRTOS on core 0 of the MCXN947, at the 12 MHz it has after a debugger's reset. Or on a RISC-V core of the RP2350, at the same speed. */
#pragma once

#ifdef __riscv
#define configMTIME_BASE_ADDRESS 0xD00001B0UL
#define configMTIMECMP_BASE_ADDRESS 0xD00001B8UL
#define configISR_STACK_SIZE_WORDS 512
#endif

#define configCPU_CLOCK_HZ 12000000
#define configTICK_RATE_HZ 1000
#ifdef TICK16
#define configTICK_TYPE_WIDTH_IN_BITS TICK_TYPE_WIDTH_16_BITS
#else
#define configTICK_TYPE_WIDTH_IN_BITS TICK_TYPE_WIDTH_32_BITS
#endif
#define configUSE_PREEMPTION 1
#define configMAX_PRIORITIES 6
#define configMINIMAL_STACK_SIZE 128
#define configMAX_SYSCALL_INTERRUPT_PRIORITY 0x20

#define configRUN_FREERTOS_SECURE_ONLY 1
#define configENABLE_TRUSTZONE 0
#define configENABLE_MPU 0
#ifdef __riscv
#define configENABLE_FPU 0
#else
#define configENABLE_FPU 1
#endif
#define configENABLE_MVE 0
#define configCHECK_HANDLER_INSTALLATION 0

#define configSUPPORT_STATIC_ALLOCATION 1
#define configKERNEL_PROVIDED_STATIC_MEMORY 1
#define configSUPPORT_DYNAMIC_ALLOCATION 1
#define configTOTAL_HEAP_SIZE (24 * 1024)
#define configUSE_IDLE_HOOK 0
#define configUSE_TICK_HOOK 0
#define configUSE_MUTEXES 1
#define configUSE_COUNTING_SEMAPHORES 1
#define configUSE_TIMERS 0

#define INCLUDE_vTaskDelay 1
#define INCLUDE_xTaskDelayUntil 1
#define INCLUDE_vTaskDelete 1
#define INCLUDE_vTaskSuspend 1

/* `make MINIMAL=1` leaves out what a debugger likes to have but need not find. */
#ifndef MINIMAL
#define configRECORD_STACK_HIGH_ADDRESS 1
#define INCLUDE_uxTaskGetStackHighWaterMark 1
#define configUSE_TRACE_FACILITY 1
/* Counts each task's time in cycles, to check the debugger's figures. */
#define configGENERATE_RUN_TIME_STATS 1
#ifdef __riscv
#define portCONFIGURE_TIMER_FOR_RUN_TIME_STATS() (void)0
#define portGET_RUN_TIME_COUNTER_VALUE() ({ unsigned cycles_; __asm volatile("csrr %0, mcycle" : "=r"(cycles_)); cycles_; })
#else
#define portCONFIGURE_TIMER_FOR_RUN_TIME_STATS() \
    (*(volatile unsigned *)0xE000EDFCu |= 1u << 24, *(volatile unsigned *)0xE0001000u |= 1u)
#define portGET_RUN_TIME_COUNTER_VALUE() (*(volatile unsigned *)0xE0001004u)
#endif
#endif

#define configASSERT(x) ((x) ? (void)0 : __builtin_trap())
