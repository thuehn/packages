/*
    IPC integration of olsrd with OpenWrt.

    The ubus interface offers following functions:
    - add_inteface '{"ifname":"wg_51820", "lqm": "0.5"}'
    - del_inteface '{"ifname":"wg_51820"}'
*/

#include <stdbool.h>

/**
 * Initialize ubus interface.
 *
 * Connect to the ubus daemon and expose the ubus functions.
 *
 * @return if initializing ubus was successful
 */
bool olsrd_add_ubus(void);
