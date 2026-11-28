/* esh component: shared between its files */
#ifndef ESH_PRIV_H
#define ESH_PRIV_H

void esp_cmds_register(void);
void esh_fs_init(void);
void esh_fs_register(void);
void esh_hw_register(void);

/* telnet password: NULL without telnet or password */
const char *esh_password(void);
/* 0 if saved in NVS, 1 if kept until the restart only, -1 if invalid */
int esh_set_password(const char *pw);
const char *esh_random_password(void);

#endif
