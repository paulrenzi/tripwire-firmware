CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined

test: test_net
	./test_net net_vectors.bin

test_net: ../tw_net.c ../tw_net_weights.h ../include/tw_net.h test_net.c
	$(CC) $(CFLAGS) -I../include -I.. -o $@ ../tw_net.c test_net.c -lm

clean:
	rm -f test_net

.PHONY: test clean
