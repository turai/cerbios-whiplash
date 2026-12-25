CC = clang
CFLAGS = -std=c23 -O2 -Wall -Wextra -Wno-c23-extensions

objects = main.o bios.o cerbios.o module.o lzx.o lzx_encode.o crypto.o bytes.o

packer: $(objects)
	$(CC) -o $@ $^

module.o: ../module/build/modload.bin

# The ROM module stub, assembled with the host clang.
../module/build/modload.bin: ../module/modload.S
	mkdir -p ../module/build
	$(CC) --target=i386-pc-linux-gnu -c $< -o modload.o
	objcopy -O binary -j .text modload.o $@ && rm modload.o

%.o: %.c *.h
	$(CC) $(CFLAGS) -c $<

test: test.o lzx.o lzx_encode.o bytes.o
	$(CC) -o lzx_test $^ && ./lzx_test

clean:
	rm -f $(objects) test.o packer lzx_test ../module/build/modload.bin

.PHONY: clean test
