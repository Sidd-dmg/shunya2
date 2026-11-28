#ifndef GATEWAY_CRASH_RECOVERY_H
#define GATEWAY_CRASH_RECOVERY_H

/* Last resort for stored data that passes validation yet still crashes the
 * firmware. During an OTA image's probation a single crash already rolls the
 * image back; this covers crash loops after it has been accepted. */

/* Call once in setup(), after persistenceBegin() and before anything is loaded.
 * Erases the settings after three crashes in a row. */
void crashRecoveryCheck(void);
/* Call from loop(). A boot that survives two minutes ends the run of crashes. */
void crashRecoveryTick(void);

#endif
