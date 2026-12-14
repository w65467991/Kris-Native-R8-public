/* The wearer's settings and the state of the glasses, as our iPhone app asks for them (business 0x0F, docs/hw/app-compat.md section 3):
   battery, brightness, temples, raise to wake and its angle. In RAM only: a trial image writes nothing. */
#ifndef RAYNEO_NUTTX_APP_SETTINGS_H
#define RAYNEO_NUTTX_APP_SETTINGS_H

#include <stdbool.h>

/* Takes the settings' messages over from the link, with the phone's time. After rayneo_link_start(). 0 or a negative errno. */
int app_settings_start(void);

/* Both once per round of the main loop. True: the wearer moved the brightness on the phone and wants to see it, light the screen. */
bool app_settings_wish(void);
void app_settings_tell(bool lit, bool folded);          /* the state now; the phone hears what has changed */

#endif
