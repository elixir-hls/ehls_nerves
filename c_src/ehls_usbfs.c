/*
 * EHLS.Nerves.USB's NIFs: control transfers to a USB device, through Linux's usbfs. The bulk endpoints of circuits are
 * ehls_nerves.c's (usb_take).
 */
#include <erl_nif.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "errors.h"

#define MAX_DATA 4096      /* usbfs' own limit is a page */

static ErlNifResourceType *file_type;

static void file_gone(ErlNifEnv *env, void *obj)
{
    (void) env;
    close(*(int *) obj);
}

static ERL_NIF_TERM error(ErlNifEnv *env, int e)
{
    return enif_make_tuple2(env, enif_make_atom(env, "error"), enif_make_atom(env, error_name(e)));
}

/* open(Path) -> {ok, File} */
static ERL_NIF_TERM nif_open(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    char path[256];
    if (enif_get_string(env, argv[0], path, sizeof(path), ERL_NIF_LATIN1) <= 0) {
        return enif_make_badarg(env);
    }
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return error(env, errno);
    }
    int *file = enif_alloc_resource(file_type, sizeof(*file));
    *file = fd;
    ERL_NIF_TERM t = enif_make_resource(env, file);
    enif_release_resource(file);
    return enif_make_tuple2(env, enif_make_atom(env, "ok"), t);
}

/* control(File, RequestType, Request, Value, Index, DataOut | LengthIn, TimeoutMs) -> ok | {ok, DataIn} */
static ERL_NIF_TERM nif_control(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[])
{
    (void) argc;
    int *file;
    unsigned type, request, value, index, n, timeout;
    ErlNifBinary out;
    unsigned char data[MAX_DATA];
    if (!enif_get_resource(env, argv[0], file_type, (void **) &file) || !enif_get_uint(env, argv[1], &type) || type > 255
        || !enif_get_uint(env, argv[2], &request) || request > 255 || !enif_get_uint(env, argv[3], &value) || value > 65535
        || !enif_get_uint(env, argv[4], &index) || index > 65535 || !enif_get_uint(env, argv[6], &timeout) || timeout == 0) {
        return enif_make_badarg(env);
    }
    if (type & 0x80) {
        if (!enif_get_uint(env, argv[5], &n) || n > MAX_DATA) {
            return enif_make_badarg(env);
        }
    } else {
        if (!enif_inspect_binary(env, argv[5], &out) || out.size > MAX_DATA) {
            return enif_make_badarg(env);
        }
        n = out.size;
        memcpy(data, out.data, n);
    }
    struct usbdevfs_ctrltransfer c = { .bRequestType = type, .bRequest = request, .wValue = value, .wIndex = index, .wLength = n,
                                       .timeout = timeout, .data = data };
    int got = ioctl(*file, USBDEVFS_CONTROL, &c);
    if (got < 0) {
        return error(env, errno);
    }
    if (!(type & 0x80)) {
        return got == (int) n ? enif_make_atom(env, "ok") : error(env, EIO);
    }
    ERL_NIF_TERM in;
    memcpy(enif_make_new_binary(env, got, &in), data, got);
    return enif_make_tuple2(env, enif_make_atom(env, "ok"), in);
}

static int load(ErlNifEnv *env, void **priv, ERL_NIF_TERM info)
{
    (void) priv;
    (void) info;
    file_type = enif_open_resource_type(env, NULL, "ehls_usbfs", file_gone, ERL_NIF_RT_CREATE, NULL);
    return file_type ? 0 : -1;
}

static ErlNifFunc funcs[] = {
    { "open_file", 1, nif_open, ERL_NIF_DIRTY_JOB_IO_BOUND },
    { "control", 7, nif_control, ERL_NIF_DIRTY_JOB_IO_BOUND },
};

ERL_NIF_INIT(Elixir.EHLS.Nerves.USB, funcs, load, NULL, NULL, NULL)
