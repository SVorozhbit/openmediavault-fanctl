/*
 * fanreg - register access helper for the IT8625E Super I/O chip.
 *
 * The chip is reachable through an index/data pair (0xA25/0xA26) that ACPI
 * claims in its ECIO OperationRegion, which is why the stock it87 driver
 * refuses to bind.  This tool talks to the very same registers the firmware
 * uses, without reserving the I/O range, and serialises concurrent access
 * with a lock file so that two processes can never interleave an
 * index/data write.
 *
 * Commands
 *   get R                     read register R (bank 0)
 *   set R V                   write register R, verify by reading it back
 *   dump                      print the whole bank 0
 *   snap FILE                 dump bank 0 into FILE
 *   bank                      print the bank register (0x06)
 *   siren SEC [ON_MS OFF_MS]  play the IT8625E beeper (fallback alarm)
 *   beeptest SEC [ON OFF]     alias of siren
 *
 * All registers live in bank 0; commands refuse to run when the bank bits
 * are set, to avoid writing to an unexpected register page.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/file.h>
#include <sys/io.h>

#define IO_BASE        0xA20
#define PORT_INDEX     (IO_BASE + 5)   /* ECIN */
#define PORT_DATA      (IO_BASE + 6)   /* ECDA */
#define REG_BANK       0x06

#define REG_BEEP_EN    0x5C
#define REG_TEMP1_MAX  0x40

#define LOCK_FILE      "/run/fanctl/hw.lock"

static int lock_fd = -1;
static volatile sig_atomic_t stop_requested = 0;

static void on_signal(int signum)
{
    (void)signum;
    stop_requested = 1;
}

static void hw_lock(void)
{
    if (lock_fd < 0) {
        lock_fd = open(LOCK_FILE, O_CREAT | O_RDWR, 0644);
        if (lock_fd < 0)
            return;
    }
    flock(lock_fd, LOCK_EX);
}

static void hw_unlock(void)
{
    if (lock_fd >= 0)
        flock(lock_fd, LOCK_UN);
}

static void reg_read(unsigned char reg, unsigned char *value)
{
    hw_lock();
    outb(reg, PORT_INDEX);
    *value = inb(PORT_DATA);
    hw_unlock();
}

static void reg_write(unsigned char reg, unsigned char value)
{
    hw_lock();
    outb(reg, PORT_INDEX);
    outb(value, PORT_DATA);
    hw_unlock();
}

static void sleep_ms(long milliseconds)
{
    struct timespec delay = { milliseconds / 1000, (milliseconds % 1000) * 1000000L };
    nanosleep(&delay, NULL);
}

/* Force a temperature alarm and toggle the beeper mask to produce a siren. */
static int play_siren(int seconds, long on_ms, long off_ms)
{
    unsigned char beep_mask, temp_limit;
    unsigned char saved = 0;
    time_t deadline;
    int on = 1;

    reg_read(REG_BEEP_EN, &beep_mask);
    reg_read(REG_TEMP1_MAX, &temp_limit);

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    stop_requested = 0;

    /* Temp1 above 0 degrees => over-temperature alarm is always active. */
    reg_write(REG_TEMP1_MAX, 0x00);

    deadline = time(NULL) + seconds;
    while (time(NULL) < deadline && !stop_requested) {
        saved = on ? (unsigned char)(beep_mask | 0x04) : beep_mask;
        reg_write(REG_BEEP_EN, saved);
        sleep_ms(on ? on_ms : off_ms);
        on = !on;
    }

    reg_write(REG_BEEP_EN, beep_mask);
    reg_write(REG_TEMP1_MAX, temp_limit);
    return 0;
}

int main(int argc, char **argv)
{
    unsigned char bank = 0;

    if (ioperm(IO_BASE, 0x100, 1) != 0) {
        perror("ioperm");
        return 2;
    }
    if (argc < 2) {
        fprintf(stderr,
                "usage: get R | set R V | dump | snap FILE | bank | siren SEC [ON OFF]\n");
        return 2;
    }

    reg_read(REG_BANK, &bank);

    if (!strcmp(argv[1], "bank")) {
        printf("0x%02X\n", bank);
        return 0;
    }

    if (!strcmp(argv[1], "get")) {
        unsigned char value;
        if (argc < 3)
            return 2;
        reg_read((unsigned char)strtoul(argv[2], NULL, 0), &value);
        printf("0x%02X\n", value);
        return 0;
    }

    if (!strcmp(argv[1], "set")) {
        unsigned char reg, value, before, after;
        if (argc < 4)
            return 2;
        if (bank & 0x60) {
            fprintf(stderr, "refusing to write: not in bank 0 (0x%02X)\n", bank);
            return 3;
        }
        reg = (unsigned char)strtoul(argv[2], NULL, 0);
        value = (unsigned char)strtoul(argv[3], NULL, 0);
        reg_read(reg, &before);
        reg_write(reg, value);
        reg_read(reg, &after);
        printf("reg 0x%02X: 0x%02X -> 0x%02X (readback 0x%02X)\n",
               reg, before, value, after);
        return (after == value) ? 0 : 4;
    }

    if (!strcmp(argv[1], "dump") || !strcmp(argv[1], "snap")) {
        FILE *output = stdout;
        if (!strcmp(argv[1], "snap")) {
            if (argc < 3)
                return 2;
            output = fopen(argv[2], "w");
            if (output == NULL) {
                perror("fopen");
                return 2;
            }
        }
        fprintf(output, "#BANK 0x%02X\n", bank);
        for (int reg = 0; reg < 256; reg++) {
            unsigned char value;
            reg_read((unsigned char)reg, &value);
            fprintf(output, "%02X %02X\n", reg, value);
        }
        if (output != stdout)
            fclose(output);
        return 0;
    }

    if (!strcmp(argv[1], "siren") || !strcmp(argv[1], "beeptest")) {
        int seconds = (argc >= 3) ? atoi(argv[2]) : 3;
        long on_ms = (argc >= 4) ? atol(argv[3]) : 400;
        long off_ms = (argc >= 5) ? atol(argv[4]) : 250;
        if (seconds <= 0 || seconds > 86400) {
            fprintf(stderr, "invalid duration\n");
            return 2;
        }
        if (on_ms < 50)
            on_ms = 50;
        if (off_ms < 20)
            off_ms = 20;
        return play_siren(seconds, on_ms, off_ms);
    }

    fprintf(stderr, "unknown command\n");
    return 2;
}
