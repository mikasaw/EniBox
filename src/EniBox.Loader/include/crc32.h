#ifndef LOADER_CRC32_H
#define LOADER_CRC32_H
#include <stdint.h>
uint32_t CRC32_Compute(const uint8_t* data, size_t length);
/* 区间 [zero_off, zero_off+zero_len) 按 0x00 参与 CRC——校验只读缓冲无需先清零再写回 */
uint32_t CRC32_ComputeZeroed(const uint8_t* data, size_t length, uint32_t zero_off, uint32_t zero_len);
#endif
