CC = tcc
CFLAGS = -Wall

all: app

app: main.o mathutil.o
	$(CC) main.o mathutil.o -o app

main.o: main.c mathutil.h
	$(CC) $(CFLAGS) -c main.c -o main.o

mathutil.o: mathutil.c mathutil.h
	$(CC) $(CFLAGS) -c mathutil.c -o mathutil.o

clean:
	rm -f main.o mathutil.o app
