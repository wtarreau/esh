// SPDX-License-Identifier: MIT
// esh for the Wio Terminal: the ESP firmware's app_main() (port/esp32/main)
// starts the shell's tasks; Seeed's rpcUnified already runs this sketch in
// a FreeRTOS task. The other files of this directory only include the
// sources, found through the include path set by the Makefile.
extern "C" void app_main(void);

void setup(void)
{
	app_main();
}

void loop(void)
{
	delay(1000);
}
