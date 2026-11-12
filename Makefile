CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -std=gnu99 -fopenmp
LDLIBS  = -lm -fopenmp

OBJS = helix_offscreen.o render.o

all: render

render: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

helix_offscreen.o: helix_offscreen.c helix_offscreen.h
	$(CC) $(CFLAGS) -c -o $@ helix_offscreen.c

render.o: render.c helix_offscreen.h
	$(CC) $(CFLAGS) -c -o $@ render.c

clean:
	rm -f render $(OBJS)

.PHONY: all clean
