#ifndef GUEST_HOST_ABI_H
#define GUEST_HOST_ABI_H

/* Android game.so links against libgravityport.so. Bump this version for
 * incompatible changes to the runtime services and shared layouts in guest.h,
 * the host's exported guest-facing symbols, or the guest loader's table/FPS
 * protocol. Changes to host implementation alone do not change this ABI. */
#define GR_GUEST_ABI_VERSION 2u

#endif
