#ifndef BLITZ_UPDATE_H
#define BLITZ_UPDATE_H
#include "downloader.h"

// Background checks can only refresh a local notice. Installation is confined
// to the interactive review process after the terminal has been restored.
int update_supported(void);
void update_check(const char *data);
const char *update_available(const char *data);
int update_review(const downloader_config_t *config, const char *mode, int interface_mode, int standalone);
#endif
