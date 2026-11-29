#include <stdint.h>
static inline uint16_t __swap_bytes(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
