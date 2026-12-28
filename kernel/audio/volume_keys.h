#ifndef SOS2_VOLUME_KEYS_H
#define SOS2_VOLUME_KEYS_H

/* A board's two volume keys, from the main loop. held samples them: +1 while
 * Volume Up alone is held, -1 for Volume Down, 0 for neither or both. They
 * are sampled every 20 ms and taken once steady for 40 ms. A press steps
 * once; a key held half a second steps again every 150 ms; keys held through
 * the boot step nothing. A step changes the level of the output in use,
 * which the header shows, as it shows the output's level when a plug goes in
 * or out. */
void volume_keys_poll(int (*held)(void));
#endif
