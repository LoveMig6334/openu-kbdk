/*
 * i2ctool.c — raw I²C for the KidBright µAI (V831), no vendor libs, no i2c-tools.
 *
 * Talks straight to /dev/i2c-N with I2C_RDWR combined transactions
 * (write register pointer, repeated-START, read), which is what
 * register-addressed RTCs/sensors require.
 *
 *   i2ctool scan [BUS]                  probe 0x03..0x77 with a 1-byte read
 *   i2ctool dump BUS ADDR [FIRST LAST]  register dump (default 0x00..0xFF)
 *   i2ctool read BUS ADDR REG [N]       N bytes (default 1) from REG
 *   i2ctool write BUS ADDR REG BYTE...  write REG then data bytes
 *
 * Scan uses a read probe, not an SMBus quick-write: quick-write is known to
 * corrupt some parts (e.g. write-enable latches); a read NAK is harmless.
 * Exit code: 0 on success, 1 on usage/open/ioctl failure (composes with the
 * sentinel rc capture in uai/kbdk exec).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

static int open_bus(long bus)
{
    char path[32];
    unsigned long funcs = 0;
    int fd;

    snprintf(path, sizeof path, "/dev/i2c-%ld", bus);
    fd = open(path, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (ioctl(fd, I2C_FUNCS, &funcs) < 0) {
        fprintf(stderr, "I2C_FUNCS: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    if (!(funcs & I2C_FUNC_I2C)) {
        fprintf(stderr, "%s lacks plain-I2C transfers (funcs=0x%lx)\n", path, funcs);
        close(fd);
        return -1;
    }
    return fd;
}

/* 1-byte read probe: ACK = device present. */
static int probe_read(int fd, unsigned addr)
{
    unsigned char b;
    struct i2c_msg m = { (unsigned short)addr, I2C_M_RD, 1, &b };
    struct i2c_rdwr_ioctl_data x = { &m, 1 };
    return ioctl(fd, I2C_RDWR, &x) < 0 ? -1 : 0;
}

/* Combined transaction: write reg pointer, repeated-START, read n bytes. */
static int reg_read(int fd, unsigned addr, unsigned reg, unsigned char *buf, unsigned n)
{
    unsigned char r = (unsigned char)reg;
    struct i2c_msg m[2] = {
        { (unsigned short)addr, 0,        1,                  &r  },
        { (unsigned short)addr, I2C_M_RD, (unsigned short)n,  buf },
    };
    struct i2c_rdwr_ioctl_data x = { m, 2 };
    return ioctl(fd, I2C_RDWR, &x) < 0 ? -1 : 0;
}

static int reg_write(int fd, unsigned addr, unsigned reg, const unsigned char *data, unsigned n)
{
    unsigned char buf[1 + 32];
    struct i2c_msg m = { (unsigned short)addr, 0, (unsigned short)(1 + n), buf };
    struct i2c_rdwr_ioctl_data x = { &m, 1 };

    if (n > 32) {
        fprintf(stderr, "write: max 32 data bytes\n");
        return -1;
    }
    buf[0] = (unsigned char)reg;
    memcpy(buf + 1, data, n);
    return ioctl(fd, I2C_RDWR, &x) < 0 ? -1 : 0;
}

static unsigned long num(const char *s)   /* accepts 0x.. or decimal */
{
    return strtoul(s, NULL, 0);
}

static int cmd_scan(long bus)
{
    int fd = open_bus(bus);
    unsigned addr, found = 0;

    if (fd < 0)
        return 1;
    printf("bus %ld:  00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f\n", bus);
    for (addr = 0x00; addr < 0x80; addr++) {
        if ((addr & 0x0f) == 0)
            printf("%02x:    ", addr);
        if (addr < 0x03 || addr > 0x77)
            printf("   ");
        else if (probe_read(fd, addr) == 0) {
            printf("%02x ", addr);
            found++;
        } else
            printf("-- ");
        if ((addr & 0x0f) == 0x0f)
            printf("\n");
    }
    printf("%u device(s)\n", found);
    close(fd);
    return 0;
}

static int cmd_dump(long bus, unsigned addr, unsigned first, unsigned last)
{
    int fd = open_bus(bus);
    unsigned row, i;

    if (fd < 0)
        return 1;
    for (row = first & ~0xfu; row <= last; row += 16) {
        unsigned char buf[16];
        printf("%02x:", row);
        if (reg_read(fd, addr, row, buf, 16) == 0) {
            for (i = 0; i < 16; i++) {
                if (row + i < first || row + i > last)
                    printf("   ");
                else
                    printf(" %02x", buf[i]);
            }
        } else {
            for (i = 0; i < 16; i++)
                printf(" --");
        }
        printf("\n");
    }
    close(fd);
    return 0;
}

static int cmd_read(long bus, unsigned addr, unsigned reg, unsigned n)
{
    int fd = open_bus(bus);
    unsigned char buf[256];
    unsigned i;

    if (fd < 0)
        return 1;
    if (n < 1 || n > sizeof buf) {
        fprintf(stderr, "read: N must be 1..256\n");
        close(fd);
        return 1;
    }
    if (reg_read(fd, addr, reg, buf, n) < 0) {
        fprintf(stderr, "read 0x%02x@0x%02x: %s\n", reg, addr, strerror(errno));
        close(fd);
        return 1;
    }
    for (i = 0; i < n; i++)
        printf("%02x%c", buf[i], (i + 1 == n) ? '\n' : ' ');
    close(fd);
    return 0;
}

static int cmd_write(long bus, unsigned addr, unsigned reg, char **argv, int n)
{
    int fd = open_bus(bus);
    unsigned char data[32];
    int i;

    if (fd < 0)
        return 1;
    if (n < 1 || n > 32) {
        fprintf(stderr, "write: 1..32 data bytes\n");
        close(fd);
        return 1;
    }
    for (i = 0; i < n; i++)
        data[i] = (unsigned char)num(argv[i]);
    if (reg_write(fd, addr, reg, data, (unsigned)n) < 0) {
        fprintf(stderr, "write 0x%02x@0x%02x: %s\n", reg, addr, strerror(errno));
        close(fd);
        return 1;
    }
    printf("ok\n");
    close(fd);
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
        "usage: i2ctool scan [BUS]\n"
        "       i2ctool dump BUS ADDR [FIRST LAST]\n"
        "       i2ctool read BUS ADDR REG [N]\n"
        "       i2ctool write BUS ADDR REG BYTE...\n"
        "numbers are hex (0x..) or decimal; default BUS 1\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 1;
    }
    if (strcmp(argv[1], "scan") == 0)
        return cmd_scan(argc > 2 ? (long)num(argv[2]) : 1);
    if (strcmp(argv[1], "dump") == 0 && argc >= 4)
        return cmd_dump((long)num(argv[2]), (unsigned)num(argv[3]),
                        argc > 4 ? (unsigned)num(argv[4]) : 0x00,
                        argc > 5 ? (unsigned)num(argv[5]) : 0xff);
    if (strcmp(argv[1], "read") == 0 && argc >= 5)
        return cmd_read((long)num(argv[2]), (unsigned)num(argv[3]),
                        (unsigned)num(argv[4]),
                        argc > 5 ? (unsigned)num(argv[5]) : 1);
    if (strcmp(argv[1], "write") == 0 && argc >= 6)
        return cmd_write((long)num(argv[2]), (unsigned)num(argv[3]),
                         (unsigned)num(argv[4]), argv + 5, argc - 5);
    usage();
    return 1;
}
