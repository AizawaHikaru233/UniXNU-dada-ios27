// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 (dada, SM8750) safe PSCI reset stub (zero SM8550 SPMI MMIO writes).
#include <stdint.h>
#include <stddef.h>

static void copy_label(char *dst, unsigned cap, const char *src)
{
    if (!dst || !cap) return;
    unsigned i = 0;
    while (i + 1 < cap && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void psci_system_reset(void)
{
    register uint64_t x0 __asm__("x0") = 0x84000009ULL; // PSCI_SYSTEM_RESET
    __asm__ volatile("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}

int boot_reset_probe(char *text, unsigned cap)
{
    copy_label(text, cap, "dada-psci-only");
    return 0;
}

int boot_reset_mark_bootloader(char *text, unsigned cap)
{
    copy_label(text, cap, "spmi-disabled");
    return -1;
}

void boot_reset_watchdog_stop(void) {}
int boot_reset_wdt_active(void) { return 0; }
void boot_reset_watchdog_ping(void) {}
int boot_reset_watchdog_sleep_suspend(void) { return 0; }
int boot_reset_watchdog_sleep_resume(void) { return 0; }

int boot_reset_watchdog(uint32_t deadline, char *text, unsigned cap)
{
    (void)deadline;
    copy_label(text, cap, "wdt-disabled");
    return -1;
}

int boot_reset_bootloader(char *text, unsigned cap)
{
    copy_label(text, cap, "psci-reset");
    psci_system_reset();
    return 0;
}

void boot_reset_psci_emergency(void)
{
    psci_system_reset();
}
