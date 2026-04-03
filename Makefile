CC=gcc
CFLAGS=-std=c11 -Wall -Wextra
LDFLAGS=-lcurl -lcjson
TARGET=folder_organizer
SRC=folder_organizer.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

windows: $(TARGET).exe

$(TARGET).exe: $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET) $(TARGET).exe *.o
