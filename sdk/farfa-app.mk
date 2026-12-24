# farfa-app.mk -- les règles du kit FarfaOS 64, incluses par le Makefile
# d'une application (voir exemple/Makefile). Il faut clang et ld.lld
# (paquets clang et lld sous Debian ou Ubuntu), et python3 pour le paquet.

NOM       ?= application
SOURCES   ?= $(NOM).c
MANIFESTE ?= manifeste.txt
KIT       ?= ..

# clang et ld.lld : la version 19 si elle est là, sinon celle par défaut.
CC := $(shell command -v clang-19 2>/dev/null || command -v clang)
LD := $(shell command -v ld.lld-19 2>/dev/null || command -v ld.lld)

CFLAGS := --target=x86_64-elf -ffreestanding -nostdlib -nostdinc -fno-pie -mno-red-zone \
          -fno-stack-protector -std=gnu11 -O2 -DCONFIG_SMP -DFARFA_USER -msse2 \
          -mcmodel=small -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
          $(addprefix -I$(KIT)/include/,inc noyau gen src build farfa)

OBJETS := $(SOURCES:.c=.o)

$(NOM).exe: $(OBJETS) $(KIT)/lib/crt.o $(KIT)/lib/libfarfa.a $(KIT)/lib/app.ld
	$(LD) -nostdlib -static --strip-debug -T $(KIT)/lib/app.ld -o $@ $(KIT)/lib/crt.o $(OBJETS) $(KIT)/lib/libfarfa.a
	@echo "$@ est prêt. « make paquet » en fait $(NOM).fapp."

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

paquet: $(NOM).fapp
$(NOM).fapp: $(NOM).exe $(MANIFESTE)
	python3 $(KIT)/farfapack.py $(NOM).exe $(MANIFESTE) $@

propre:
	rm -f $(OBJETS) $(NOM).exe $(NOM).fapp

.PHONY: paquet propre
