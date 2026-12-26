# WCN36xx wire definitions

Hardware wire definitions (not Linux's ABI) from Linux v6.12's
[`drivers/net/wireless/ath/wcn36xx`](https://github.com/torvalds/linux/tree/v6.12/drivers/net/wireless/ath/wcn36xx),
ISC licensed; each file keeps its notice. `hal.h` is unchanged. `dxe.h` and
`txrx.h` (`bd.h` here) keep only wire definitions, without Linux's includes,
driver bookkeeping and prototypes. `config.h` holds the production startup
defaults from `smd.c`. SOS2 implements its own scheduler, transport, DMA and
station state machines (`boards/redmi2/`).
