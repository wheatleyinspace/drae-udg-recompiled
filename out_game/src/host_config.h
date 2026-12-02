#ifndef RECOMP_HOST_CONFIG_H
#define RECOMP_HOST_CONFIG_H

#include <stdint.h>

void recomp_todo_hit(const void *cpu, uint64_t va, const char *text);
void sse_pcmpistri(void *cpu, const void *a_xmm, const void *b_xmm, uint8_t imm);
void sse_cvttpd2dq(void *dst_xmm, const void *src_xmm);
void sse_cvtpd2dq(void *dst_xmm, const void *src_xmm);

#ifndef RECOMP_TODO
#define RECOMP_TODO(va, text) recomp_todo_hit(c, (uint64_t)(va), (text))
#endif

#endif /* RECOMP_HOST_CONFIG_H */
