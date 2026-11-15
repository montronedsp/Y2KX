CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -std=gnu99 -fopenmp
LDLIBS  = -lm -fopenmp

COMMON_OBJS = grade.o render.o

all: render render_xspiro

render: $(COMMON_OBJS) helix_offscreen.o
	$(CC) $(CFLAGS) -o $@ $(COMMON_OBJS) helix_offscreen.o $(LDLIBS)

render_xspiro: $(COMMON_OBJS) xspiro_offscreen.o
	$(CC) $(CFLAGS) -o $@ $(COMMON_OBJS) xspiro_offscreen.o $(LDLIBS)

grade.o: grade.c grade.h helix_offscreen.h
	$(CC) $(CFLAGS) -c -o $@ grade.c

helix_offscreen.o: helix_offscreen.c helix_offscreen.h grade.h
	$(CC) $(CFLAGS) -c -o $@ helix_offscreen.c

xspiro_offscreen.o: xspiro_offscreen.c helix_offscreen.h grade.h
	$(CC) $(CFLAGS) -c -o $@ xspiro_offscreen.c

render.o: render.c helix_offscreen.h
	$(CC) $(CFLAGS) -c -o $@ render.c

clean:
	rm -f render render_xspiro $(COMMON_OBJS) helix_offscreen.o xspiro_offscreen.o

.PHONY: all clean
