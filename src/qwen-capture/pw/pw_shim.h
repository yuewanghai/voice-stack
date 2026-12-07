#ifndef PWSHIM_H
#define PWSHIM_H

#ifdef __cplusplus
extern "C" {
#endif

/* RT 线程回调：mono 为 f32 单声道，frames 为帧数，rate 为设备协商出的采样率。 */
typedef struct {
    void (*on_pcm)(void *ud, const float *mono, unsigned frames, unsigned rate);
    void *ud;
} pwshim_cb;

int pwshim_start(const char *name, const char *target, pwshim_cb cb, int *out_err);

/* 目标节点是否已从 registry 消失（设备拔掉/节点销毁）。 */
int pwshim_target_lost(void);
void pwshim_stop(void);

int pwshim_rate(void);
int pwshim_channels(void);
int pwshim_format(void);
int pwshim_state(void);
const char *pwshim_error(void);
unsigned long long pwshim_callbacks(void);
unsigned long long pwshim_missed(void);
unsigned long long pwshim_overflow(void);

#ifdef __cplusplus
}
#endif
#endif
