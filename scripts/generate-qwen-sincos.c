#include <math.h>
#include <stdint.h>
#include <stdio.h>

/* Match linux-gpgpu-driver/lib/src/transformer.c:compute_sincos_table.
 * The FP32 operations and libm calls are deliberate; Python float64 is not
 * a bitwise substitute for the checked-in sincos.bin checksum. */
int main(int argc, char **argv)
{
    float freq[32];
    FILE *output;

    if (argc != 2) return 2;
    for (int k = 0; k < 32; k++) {
        freq[k] = 1.0f / powf(1000000.0f,
                              (2.0f * (float)k) / (float)64);
    }
    output = fopen(argv[1], "wb");
    if (!output) return 1;
    for (int pos = 0; pos < 2048; pos++) {
        for (int k = 0; k < 32; k++) {
            float angle = (float)pos * freq[k];
            float pair[2] = { cosf(angle), sinf(angle) };
            if (fwrite(pair, sizeof(pair), 1, output) != 1) {
                fclose(output);
                return 1;
            }
        }
    }
    return fclose(output) == 0 ? 0 : 1;
}
