CC = gcc
CFLAGS = -g -Wall
TARGET = app
OBJS = main.o add.o
$(TARGET):$(OBJS)
	$(CC) $(CFLAGS) -o $@ $^
%.o:%.c
	$(CC) $(CFLAGS) -c $< -o $@
main.o:main.c add.h
add.o:add.c add.h

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
