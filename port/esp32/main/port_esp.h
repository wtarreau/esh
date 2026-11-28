#ifndef PORT_ESP_H
#define PORT_ESP_H

int  esp_fs_init(void);
int  esp_sd_mount(void);
int  esp_sd_unmount(void);
void *esp_sd_card(void);           /* sdmmc_card_t *, NULL if not mounted */
const char *esp_net_init(void);    /* NULL, or what failed */
void esp_cmds_register(void);

#endif
