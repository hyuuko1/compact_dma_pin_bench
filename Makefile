.PHONY: all kmod user clean

all: kmod user

kmod:
	$(MAKE) -C kmod

user:
	$(MAKE) -C user

clean:
	$(MAKE) -C kmod clean
	$(MAKE) -C user clean
