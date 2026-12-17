ROOT = ../..
SRCS = main.c
TARGET = cde_json_viewer

all: $(TARGET)

include $(ROOT)/example/common.mk

$(TARGET): $(SRCS) $(ROOT)/libcwist.a
	$(CC) $(CWIST_CFLAGS) -o $@ $(SRCS) $(CWIST_LIBS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
