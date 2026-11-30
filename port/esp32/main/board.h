/* esh firmware: shared between its files */
#ifndef BOARD_H
#define BOARD_H

/* the display and its "lcd" command; <0 if it cannot be set up */
int esh_lcd_init(void);

/* the OLED and its "oled" command; <0 if it cannot be set up */
int oled_init(void);

#endif
