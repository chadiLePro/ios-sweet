#ifndef A52Q_UI_BRIDGE_H
#define A52Q_UI_BRIDGE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int a52q_ui_framebuffer(uint64_t *, uint32_t *, uint32_t *, uint32_t *);
uintptr_t a52q_ui_pixels(void);
int a52q_ui_flush(void);
int a52q_ui_flush_quiet(void);
int a52q_ui_physical_allowed(uint64_t, uint32_t, uint32_t, uint32_t);
void a52q_ui_observe(unsigned, const char *);
void a52q_ui_heartbeat(unsigned);
/* V88 speed: write-combining push target (0 = Device path) and A52PERF counters. */
uintptr_t a52q_ui_push_base(void);
int a52q_ui_set_fast(int);
void a52q_ui_perf_compose(uint64_t);
void a52q_ui_perf_push(uint64_t, unsigned);
void a52q_ui_perf_report(unsigned, unsigned);
/* GPU phase 9 (a52q_gpu.c, a52qgpu=12): GPU copies the shadow into the panel. */
int a52q_gpu_present_register(const void *, uint64_t);
int a52q_gpu_present(const void *, uint64_t);
#ifdef __cplusplus
}
#endif
#endif
