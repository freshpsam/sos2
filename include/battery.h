#ifndef SOS2_BATTERY_H
#define SOS2_BATTERY_H
#include "platform.h"

/* What the battery icon shows. charger: a charger is connected; charging: it
 * charges the battery; percent: the level (battery.c). A board reads either
 * a gauge's level into percent or, for a struct battery_cell, the cell's
 * voltage into millivolts. */
struct battery_view {
    bool available, charger, charging;
    unsigned percent, millivolts;
};

/* A cell known only by its voltage, whose charge battery.c counts. */
struct battery_cell {
    const uint16_t *ocv;      /* open-circuit mV at each 5% from 100% down (21) */
    unsigned capacity_mah;    /* a full charge */
    unsigned resistance_mohm; /* the cell's, and its path to where it is read */
    unsigned standby_ma;      /* the whole device's in standby */
    unsigned light_ma;        /* the whole device's lightest awake load */
    unsigned charge_ma;       /* a charger's current into the cell, as a first guess */
};

void battery_init(void);
const struct battery_view *battery_view(void);
/* The screen going off and on: no polls while it is off. */
void battery_standby(bool active);
bool battery_pending(void);
void battery_service(void *);
#endif
