CFLAGS ?= -O2 -Wall -Wextra -Werror

all: pin_helper

pin_helper: pin_helper.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f pin_helper
