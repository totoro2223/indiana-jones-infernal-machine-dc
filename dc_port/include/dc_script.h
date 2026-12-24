#pragma once
#include <dc/maple/controller.h>
#include <dc/maple.h>
cont_state_t *dc_script_pad(void); /* mando del guion (opcion IJIM_SCRIPT) */

/* El mando del puerto `port`, o NULL si no hay. */
static inline cont_state_t *dc_pad(int port)
{
#ifdef IJIM_SCRIPT_FILE
    return port ? NULL : dc_script_pad();
#else
    maple_device_t *d = maple_enum_type(port, MAPLE_FUNC_CONTROLLER);
    return d ? (cont_state_t *)maple_dev_status(d) : NULL;
#endif
}
