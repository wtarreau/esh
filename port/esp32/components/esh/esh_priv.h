/* esh component: shared between its files */
#ifndef ESH_PRIV_H
#define ESH_PRIV_H

void esh_esp_cmds_register(void);
void esh_fs_init(void);
void esh_fs_register(void);
void esh_hw_register(void);
void esh_jobs_register(void);
void esh_buttons_register(void);
int  esh_buttons_held(void);    /* the first configured button is held */
void esh_bt_register(void);
int esh_bt_key(void);

/* the console stream, NULL without console; a shell with the settings
 * of esh_start(); the stack of a shell task
 */
struct esh_stream *esh_boot_console(void);
struct esh_ctx *esh_new_shell(struct esh_stream *s);
int esh_stack(void);

/* telnet password: NULL without telnet or password */
const char *esh_password(void);
/* 0 if saved in NVS, 1 if kept until the restart only, -1 if invalid */
int esh_set_password(const char *pw);
const char *esh_random_password(void);

#endif
