# SPDX-License-Identifier: GPL-2.0
# Host model of drivers/soc/samsung/crownlte-max77705-pmic.c (int15 s1):
# the real driver against a simulated MAX77705 0x66 register file and PWM timer.
# make && ./model [-v]; PMIC_SRC=<driver .c> selects another driver source.
CFLAGS ?= -std=gnu11 -O1 -g -Wall -Wno-unused-function -Wno-unused-variable -Werror -fsanitize=address,undefined
PMIC_SRC ?= ../../../../drivers/soc/samsung/crownlte-max77705-pmic.c
model: model.c kshim.h $(PMIC_SRC)
	$(CC) $(CFLAGS) -I. -Ishim -DPMIC_SRC='"$(PMIC_SRC)"' -o $@ model.c
clean:
	rm -f model
