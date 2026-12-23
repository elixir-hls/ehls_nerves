# The NIF, built by elixir_make; Nerves gives CC, CFLAGS, LDFLAGS and ERTS_INCLUDE_DIR for the target.
# EHLS_NERVES_MODEL=1 (mix test): registers modelled in C instead of a mapped device (c_src/model.h).
PRIV = $(MIX_APP_PATH)/priv
ERTS_INCLUDE_DIR ?= $(shell erl -noshell -eval "io:format(\"~ts/erts-~ts/include\", [code:root_dir(), erlang:system_info(version)])." -s init stop)
ifeq ($(EHLS_NERVES_MODEL),1)
MODEL = -DEHLS_NERVES_MODEL
endif

all: $(PRIV)/ehls_nerves.so $(PRIV)/ehls_usbfs.so

$(PRIV)/%.so: c_src/%.c $(wildcard c_src/*.h) Makefile
	mkdir -p $(PRIV)
	$(CC) $(CFLAGS) $(MODEL) -O2 -fPIC -shared -std=gnu11 -Wall -Wextra -I$(ERTS_INCLUDE_DIR) $(LDFLAGS) -o $@ $<

clean:
	rm -f $(PRIV)/ehls_nerves.so $(PRIV)/ehls_usbfs.so
