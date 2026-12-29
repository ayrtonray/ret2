.POSIX:

HARNESS = tools
CPPFLAGS = -I. -D_POSIX_C_SOURCE=200809L
CFLAGS = -std=c99 -pedantic -Wall -Wextra -Os

LIB = libret2.a
IOLIB = libret2-io.a
LIVELIB = libret2-live.a
OBJ = ret2.o sha256.o
IOOBJ = io/ret2_io.o
LIVEOBJ = live/ret2_live.o live/ret2_live_log.o live/ret2_verify.o
TEST = test_ret2
IOTEST = test_io
BENCH = bench_io
EXAMPLE = examples/live
WEATHER = examples/weather

all: ${LIB} ${IOLIB} ${LIVELIB} ${EXAMPLE} ${WEATHER}

${LIB}: ${OBJ}
	${AR} rcs $@ ${OBJ}

${IOLIB}: ${IOOBJ}
	${AR} rcs $@ ${IOOBJ}

${LIVELIB}: ${LIVEOBJ}
	${AR} rcs $@ ${LIVEOBJ}

${TEST}: test.o ${LIB}
	${CC} ${LDFLAGS} -o $@ test.o ${LIB} ${LDLIBS}

${IOTEST}: io/test_io.o ${IOLIB} ${LIB}
	${CC} ${LDFLAGS} -o $@ io/test_io.o ${IOLIB} ${LIB} ${LDLIBS}

${BENCH}: bench/io.o ${IOLIB} ${LIB}
	${CC} ${LDFLAGS} -o $@ bench/io.o ${IOLIB} ${LIB} ${LDLIBS}

live/test_live: live/test_live.o ${LIVELIB} ${LIB}
	${CC} ${LDFLAGS} -o $@ live/test_live.o ${LIVELIB} ${LIB} ${LDLIBS}

${EXAMPLE}: examples/live.o ${LIVELIB} ${LIB}
	${CC} ${LDFLAGS} -o $@ examples/live.o ${LIVELIB} ${LIB} ${LDLIBS}

${WEATHER}: examples/weather.o ${LIB}
	${CC} ${LDFLAGS} -o $@ examples/weather.o ${LIB} ${LDLIBS}

.c.o:
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ $<

io/ret2_io.o: io/ret2_io.c io/ret2_io.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ io/ret2_io.c

io/test_io.o: io/test_io.c io/ret2_io.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ io/test_io.c

bench/io.o: bench/io.c io/ret2_io.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ bench/io.c

live/ret2_live.o: live/ret2_live.c live/ret2_live.h live/ret2_live_log.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ live/ret2_live.c

live/ret2_live_log.o: live/ret2_live_log.c live/ret2_live_log.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ live/ret2_live_log.c

live/ret2_verify.o: live/ret2_verify.c live/ret2_live.h live/ret2_live_log.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ live/ret2_verify.c

live/test_live.o: live/test_live.c live/ret2_live.h live/ret2_live_log.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ live/test_live.c

examples/live.o: examples/live.c live/ret2_live.h live/ret2_live_log.h ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ examples/live.c

examples/weather.o: examples/weather.c ret2.h
	${CC} ${CPPFLAGS} ${CFLAGS} -c -o $@ examples/weather.c

ret2.o: ret2.h sha256.h
sha256.o: sha256.h
test.o: ret2.h

test: ${TEST} ${IOTEST} live/test_live ${EXAMPLE} ${WEATHER}
	./test.sh

bench: ${BENCH}
	./bench_io

lint:
	${HARNESS}/bin/slint *.c *.h *.sh Makefile proof/*.c hol/*Script.sml io/*.c io/*.h bench/*.c live/*.c live/*.h examples/*.c tools/bin/*

check: lint
	${HARNESS}/bin/sprove .

clean:
	rm -f ${LIB} ${IOLIB} ${LIVELIB} ${TEST} ${IOTEST} bench_io \
		live/test_live ${OBJ} test.o io/ret2_io.o io/test_io.o \
		bench/io.o live/ret2_live.o live/ret2_live_log.o \
		live/ret2_verify.o live/test_live.o examples/live.o ${EXAMPLE} \
		examples/weather.o ${WEATHER}

.PHONY: all test bench lint check clean
