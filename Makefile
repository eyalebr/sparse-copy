CC     = gcc
CFLAGS = -std=c17 -Wall -Wextra -Werror -pedantic
TARGET = sparse_copy

all: $(TARGET)

$(TARGET): sparse_copy.c
	$(CC) $(CFLAGS) sparse_copy.c -o $(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all clean
