#include "best1700_io.h"

__attribute__((section(".build_info"), used))
static const char build_info[] = "\nCHIP=best1700\nPROJECT=Independent AP lab\n";

void ap_main(void)
{
    best1700_uart_init();
    best1700_uart_write("AP-LAB: boot\r\n");
    best1700_uart_write(best1700_crown_init() ? "AP-LAB: OTS ready\r\n" : "AP-LAB: OTS unavailable\r\n");

    unsigned selection = 0;
    bool confirmed = false;
    struct best1700_crown crown = {0};
    best1700_present(selection, confirmed);
    best1700_uart_write("AP-LAB: display ready\r\n");

    for (;;) {
        uint32_t now = best1700_ticks();
        enum best1700_input event = best1700_crown_sample(&crown);
        if (event == BEST1700_PRESS) {
            confirmed = !confirmed;
            best1700_present(selection, confirmed);
            best1700_uart_write("AP-LAB: crown press\r\n");
        } else if (event == BEST1700_FORWARD || event == BEST1700_BACKWARD) {
            selection = (selection + (event == BEST1700_FORWARD ? 1u : 2u)) % 3u;
            confirmed = false;
            best1700_present(selection, confirmed);
            best1700_uart_write(event == BEST1700_FORWARD ? "AP-LAB: crown forward\r\n" : "AP-LAB: crown backward\r\n");
        }
        while (best1700_ticks() - now < 5 * BEST1700_TICKS_PER_MS) { }
    }
}
