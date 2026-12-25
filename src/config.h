#ifndef NQGUARD_CONFIG_H
#define NQGUARD_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define NQGUARD_DATA_DIR "C:\\ProgramData\\NQGuard"
#define NQGUARD_CONFIG_PATH NQGUARD_DATA_DIR "\\NQGuard.ini"
#define NQGUARD_LOG_PATH NQGUARD_DATA_DIR "\\NQGuard.log"
#define NQGUARD_MODE_COUNT 3
#define NQGUARD_GFX_AUTO 0u
#define NQGUARD_GFX_AUTO_VALUE 0xffffu
#define NQGUARD_PPT_MIN_MW 60000u
#define NQGUARD_PPT_MAX_MW 120000u

struct nqguard_mode {
    char name[24];
    uint32_t gfx_max_mhz;
    uint32_t ppt_limit_mw;
};

struct nqguard_config {
    uint32_t gfx_min_mhz;
    int start_mode;
    int log_enabled;
    struct nqguard_mode modes[NQGUARD_MODE_COUNT];
};

void ConfigDefaults(struct nqguard_config *cfg);
void ConfigEnsureFile(void);
int ConfigLoad(struct nqguard_config *out, uint32_t hw_min_mhz, uint32_t hw_max_mhz,
               char *err, size_t errsz);

#endif
