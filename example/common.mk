# Shared by the examples that link the whole library. ROOT is the CWIST
# source tree. The compile and link flags come from the root Makefile, so
# they follow its configuration (CWIST_TLS, CWIST_HTTP3, SANITIZE, ...).
CWIST_CFLAGS := $(shell $(MAKE) -s --no-print-directory -C $(ROOT) example-cflags)
CWIST_LIBS := $(shell $(MAKE) -s --no-print-directory -C $(ROOT) example-libs)

$(ROOT)/libcwist.a:
	$(MAKE) -C $(ROOT) libcwist.a
