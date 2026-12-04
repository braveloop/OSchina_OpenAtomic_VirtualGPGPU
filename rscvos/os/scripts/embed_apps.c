#include <stdio.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
    const char *apps[] = {"gpuumd", "gpuwait", "tgpucuda", "tgpuqwen"};
    const int count = sizeof(apps) / sizeof(apps[0]);
    char path[1024];
    struct stat info;
    if (argc != 3) {
        fprintf(stderr, "usage: embed_apps APP_BIN_DIR OUTPUT_ASM\n");
        return 1;
    }
    for (int i = 0; i < count; i++) {
        int n = snprintf(path, sizeof(path), "%s/%s", argv[1], apps[i]);
        if (n < 0 || (size_t)n >= sizeof(path) ||
            stat(path, &info) || !S_ISREG(info.st_mode) || !info.st_size) {
            fprintf(stderr, "missing or empty app binary: %s/%s\n",
                    argv[1], apps[i]);
            return 1;
        }
    }
    FILE *output = fopen(argv[2], "w");
    if (!output) {
        perror(argv[2]);
        return 1;
    }
    fprintf(output, ".align 3\n.section .data\n.global _num_app\n"
                    "_num_app:\n.quad %d\n", count);
    for (int i = 0; i < count; i++)
        fprintf(output, ".quad app_%d_start\n", i);
    fprintf(output, ".quad app_%d_end\n", count - 1);
    for (int i = 0; i < count; i++) {
        fprintf(output, ".section .data\n.global app_%d_start\n"
                        ".global app_%d_end\n.align 3\n"
                        "app_%d_start:\n.incbin \"%s/%s\"\n"
                        "app_%d_end:\n",
                i, i, i, argv[1], apps[i], i);
    }
    if (fclose(output)) {
        perror(argv[2]);
        return 1;
    }
    return 0;
}
