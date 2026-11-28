#ifndef PORT_ESP_H
#define PORT_ESP_H

int  esp_fs_init(void);
const char *esp_net_init(void);    /* NULL, or what failed */
void esp_cmds_register(void);

#endif
