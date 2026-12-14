/* The firmware with one more thread, which calls power_now() every millisecond while the power thread charges, reads and switches off.
 * A gauge wakes up from ship mode when it is read: without the lock in power.c this run fails there. It also takes a write only after two
 * unlocking writes in a row. That the threads meet just between these two did not happen here even without the lock: the emulator's
 * transfers take no time. Build and run:
 *   build_nuttx.py --confirm --charge-writes --power-off --source tests/power/now_image.c --config 'CONFIG_INIT_ENTRYPOINT="now_main"'
 *   tests/power/emulator.py IMAGE OUT charge */
#include <nuttx/config.h>
#include <nuttx/kthread.h>

#include "input.h"
#include "power.h"

int rayneo_main(int argc, char **argv);

static int reader(int argc, char **argv)
{
    struct power_now now;
    unsigned long good = 0, bad = 0;

    (void)argc, (void)argv;
    io_sleep_ms(5000);
    for (;;) {
        *(power_now(&now) || !now.cell[0].present || !now.cell[1].present ? &bad : &good) += 1;
        if ((good + bad) % 4000 == 0)
            io_log("now: %lu good, %lu bad, %ld + %ld uA, average %ld + %ld uA, %u mV, %s\n", good, bad, (long)now.cell[0].ua, (long)now.cell[1].ua,
                   (long)now.cell[0].average_ua, (long)now.cell[1].average_ua, now.cell[0].mv, now.source ? "charger" : "no charger");
        io_sleep_ms(1);
    }
    return 0;
}

int now_main(int argc, char **argv)
{
    kthread_create("now", 150, 2048, reader, NULL);
    return rayneo_main(argc, argv);
}
