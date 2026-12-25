#ifndef NQGUARD_SMU_H
#define NQGUARD_SMU_H

#include <stddef.h>
#include <stdint.h>

struct gpu;

#define NAVI33_PPT_LIMIT_MIN_MW 60000u
#define NAVI33_PPT_LIMIT_MAX_MW 120000u
#define NAVI33_PPT_EASY_SAFE_MW 100000u

enum smu_dpm_limit {
    SMU_DPM_LIMIT_MIN,
    SMU_DPM_LIMIT_MAX,
    SMU_DPM_LIMIT_DC_MAX
};

int smu_mailbox_ready(struct gpu *gpu);
int smu_get_version(struct gpu *gpu, uint32_t *version, char *err, size_t errlen);
int smu_get_driver_if_version(struct gpu *gpu, uint32_t *version, char *err, size_t errlen);
int smu_get_running_features(struct gpu *gpu, uint32_t *low, uint32_t *high,
                             char *err, size_t errlen);
int smu_get_ppt_watts(struct gpu *gpu, uint32_t *watts, char *err, size_t errlen);
int smu_get_dpm_limit(struct gpu *gpu, enum smu_dpm_limit which, uint32_t clk_id,
                      uint32_t *mhz, char *err, size_t errlen);
int smu_get_dpm_level(struct gpu *gpu, uint32_t clk_id, uint32_t index,
                      uint32_t *mhz, char *err, size_t errlen);
int smu_set_soft_min(struct gpu *gpu, uint32_t clk_id, uint32_t mhz_or_auto,
                     char *err, size_t errlen);
int smu_set_soft_max(struct gpu *gpu, uint32_t clk_id, uint32_t mhz_or_auto,
                     char *err, size_t errlen);
int smu_set_ppt_watts(struct gpu *gpu, uint32_t watts, char *err, size_t errlen);

#endif
