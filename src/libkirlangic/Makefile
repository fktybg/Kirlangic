ifeq ($(origin CC),default)
CC := musl-gcc
endif
CFLAGS := -std=c11 -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections -I../../include
LIB    := libkirlangic.a
TEST   := test_libkirlangic

all: $(LIB)

$(LIB): libkirlangic.o
	ar -rcs $@ $<

libkirlangic.o: libkirlangic.c ../../include/libkirlangic.h
	$(CC) $(CFLAGS) -c $< -o $@

test: $(LIB) test_libkirlangic.c
	$(CC) $(CFLAGS) test_libkirlangic.c $(LIB) -o $(TEST)
	./$(TEST)

clean:
	rm -f libkirlangic.o $(LIB) $(TEST)
