CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined
PARTS = ../tw_net.c ../tw_net_int16.h ../tw_net_weights.h ../tw_net_weights_int16.h ../include/tw_net.h test_net.c

test: test_net test_net_int16
	./test_net net_vectors.bin
	./test_net_int16 net_vectors.bin

test_net: $(PARTS)
	$(CC) $(CFLAGS) -DTW_NET_INT16=0 -I../include -I.. -o $@ ../tw_net.c test_net.c -lm

test_net_int16: $(PARTS)
	$(CC) $(CFLAGS) -DTW_NET_INT16=1 -I../include -I.. -o $@ ../tw_net.c test_net.c -lm

clean:
	rm -f test_net test_net_int16

.PHONY: test clean
