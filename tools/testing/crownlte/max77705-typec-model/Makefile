# Host model of the hw4 USB-C role/VBUS/latch state machine (Documentation/crownlte/hardware-4.md).
# make && ./model [storms]
CFLAGS ?= -std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -fsanitize=address,undefined
model: model.c kshim.h ../../../../drivers/soc/samsung/exynos9810-max77705-muic.c
	$(CC) $(CFLAGS) -I. -Ishim -o $@ model.c
clean:
	rm -f model
