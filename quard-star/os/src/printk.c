#include <timeros/os.h>

void uart_puts(char *s)
{
    while (*s) {
        sbi_console_putchar(*s++);
    }
}

static char out_buf[1000];

static int _vprintf(const char *format, va_list args)
{
    va_list count_args;
    va_list write_args;

    va_copy(count_args, args);
    int result = _vsnprintf(NULL, -1, format, count_args);
    va_end(count_args);

    if (result + 1 >= sizeof(out_buf)) {
        uart_puts("error: output string size overflow\n");
        while (1) {
        }
    }

    va_copy(write_args, args);
    _vsnprintf(out_buf, result + 1, format, write_args);
    va_end(write_args);
    uart_puts(out_buf);
    return result;
}

int printk(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = _vprintf(format, args);
    va_end(args);
    return result;
}

void panic(char *message)
{
    printk("panic: ");
    printk(message);
    printk("\n");
    while (1) {
    }
}
