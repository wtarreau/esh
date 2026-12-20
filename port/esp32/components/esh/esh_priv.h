/* esh component: shared between its files */
#ifndef ESH_PRIV_H
#define ESH_PRIV_H

void esh_fs_init(void);
void esh_buttons_setup(void);
int  esh_buttons_held(void);    /* the first configured button is held */
int  esh_buttons_polling(void); /* the polls run (ESH_DEBUG_SLEEP) */
int esh_bt_key(void);

/* the console stream, NULL without console */
struct esh_stream *esh_boot_console(void);

/* telnet password: NULL without telnet or password */
const char *esh_password(void);
/* 0 if saved in NVS, 1 if kept until the restart only, -1 if invalid */
int esh_set_password(const char *pw);
const char *esh_random_password(void);

#endif
