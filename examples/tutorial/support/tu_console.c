#include <rvos/types.h>
#include <rvos/sbi.h>

void tu_puts(const char *message)
{
    while (*message) {
        sbi_console_putchar(*message++);
    }
}

void tu_print_dec(u64 value)
{
    char digits[21];
    u32 count = 0;

    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (count) {
        sbi_console_putchar(digits[--count]);
    }
}

void tu_print_hex(u64 value)
{
    const char digits[] = "0123456789abcdef";
    tu_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        sbi_console_putchar(digits[(value >> shift) & 15]);
    }
}
