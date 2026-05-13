CC      = gcc
CFLAGS  = -Wall -Wextra -Wpedantic -g
LDFLAGS = -lpthread
TARGET  = gateway
SRC     = gateway.c

.PHONY: all clean run mock

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

# Run the mock hardware in the background, then start the gateway
run: all
	@echo "Starting mock hardware..."
	bash mock_hardware.sh &
	sleep 1
	@echo "Starting gateway..."
	./$(TARGET)

# Check for thread/race errors with Helgrind
valgrind: all
	valgrind --tool=helgrind --trace-children=yes ./$(TARGET)

clean:
	rm -f $(TARGET) temp_history.log spi_data.csv
	rm -f /tmp/virt_dev_i2c /tmp/virt_dev_spi
