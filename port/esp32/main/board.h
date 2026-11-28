/* esh firmware: shared between its files */
#ifndef BOARD_H
#define BOARD_H

/* the SPI bus of the SD card and the LCD, set up at the first call: its
 * host, or -1
 */
int spi_bus(void);

/* the display and its "lcd" command; <0 if it cannot be set up */
int lcd_init(void);

#endif
