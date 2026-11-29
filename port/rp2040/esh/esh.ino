// SPDX-License-Identifier: MIT
// esh for the RP2040 (arduino-pico): the ESP firmware's app_main()
// (port/esp32/main) starts the shell's tasks. Including FreeRTOS.h makes
// sure the build has FreeRTOS (os=freertos), this sketch running in one
// of its tasks. The other files of this directory only include the
// sources, found through the include path set by the Makefile.
#include <FreeRTOS.h>

extern "C" void app_main(void);

void setup(void)
{
	app_main();
}

void loop(void)
{
	delay(1000);
}
