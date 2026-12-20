/* Fragmento de SamplerSign para un coeficiente x[r].
   Se omiten la expansion SHAKE256x4, los bucles externos
   y la extraccion de c y del bit de signo de a. */
uint32_t v0 = 0;
uint32_t v1 = 0;
for (uint32_t z = 0; z < HAWK_SAMPLER_TABLE_LEN; z++) {
    if (u80_less(c, HAWK_T0[z])) {
        v0++;
    }
    if (u80_less(c, HAWK_T1[z])) {
        v1++;
    }
}

int16_t v;
if (get_bit(t, r) == 0) {
    v = (int16_t)(2 * v0);
} else {
    v = (int16_t)(2 * v1 + 1);
}

if (a >= 0x8000000000000000ULL) {
    v = (int16_t)(-v);
}
x[r] = v;
