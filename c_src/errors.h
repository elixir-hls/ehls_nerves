/* errno as the atoms File and :gen_tcp use */
#include <errno.h>

static const char *error_name(int e)
{
    switch (e) {
    case ENOENT: return "enoent";
    case EACCES: case EPERM: return "eacces";
    case ENODEV: return "enodev";
    case EINVAL: return "einval";
    case EBUSY: return "ebusy";
    case ENOMEM: return "enomem";
    case EPIPE: return "epipe";
    case ETIMEDOUT: return "etimedout";
    case EOPNOTSUPP: return "eopnotsupp";
    default: return "eio";
    }
}
