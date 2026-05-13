# Embedded Linux Gateway

A multi-process, multi-threaded sensor gateway for embedded Linux systems, written in C.
It demonstrates the Producer-Consumer pattern using `fork()`, POSIX threads, and mutexes
to safely read from two hardware buses simultaneously and log their data to files.

## Overview

The gateway simulates a real embedded scenario where two hardware peripherals — an I2C
temperature sensor and an SPI accelerometer — produce data at different rates. The program
reads both in parallel, validates every packet, and writes clean logs without ever corrupting
shared data.

```
main()
 ├── Process A — I2C Manager (parent)
 │    ├── Thread 1 (Reader) → reads /tmp/virt_dev_i2c  → validates address 0x48
 │    └── Thread 2 (Logger) → writes temp_history.log  → every 2 seconds
 │
 └── Process B — SPI Manager (child)
      ├── Thread 1 (Reader) → reads /tmp/virt_dev_spi  → validates XOR checksum
      └── Thread 2 (Logger) → writes spi_data.csv      → every 1 second
```

## Files

| File | Purpose |
|---|---|
| `gateway.c` | Main program — all processes and threads |
| `mock_hardware.sh` | Simulates I2C and SPI devices via named pipes (FIFOs) |
| `Makefile` | Build, run, and valgrind targets |
| `temp_history.log` | Generated — temperature readings over time |
| `spi_data.csv` | Generated — accelerometer x,y,z readings over time |

## Requirements

- GCC with POSIX support
- Linux (named pipes, `fork()`, pthreads)
- `valgrind` (optional, for thread error checking)

## Build & Run

```bash
# Build
make

# Terminal 1 — start mock hardware
bash mock_hardware.sh

# Terminal 2 — run the gateway
./gateway

# Watch the output files live
tail -f temp_history.log
tail -f spi_data.csv

# Stop both with Ctrl-C
```

## Key Concepts

**Two processes via `fork()`** — each process owns one hardware bus and has its own
independent memory space.

**Mutex-protected shared state** — each process has a shared resource (a `char[32]` buffer
for I2C, an `accel_t` struct for SPI) guarded by a `pthread_mutex_t`. The Reader thread
writes to it; the Logger thread reads from it.

**Snapshot pattern** — the Logger locks the mutex only long enough to copy the shared data
into a local variable, then releases the lock before doing any file I/O. This keeps the
critical section tiny and prevents slow disk writes from blocking the Reader.

**Signal handling** — both processes handle `SIGINT` and `SIGPIPE` gracefully, setting a
`volatile sig_atomic_t` flag that causes all threads to exit their loops cleanly.

**Packet validation** — the I2C reader checks for the device address `0x48`; the SPI reader
verifies an XOR checksum (`start ^ x ^ y ^ z`) and discards any corrupt frame.

## Debugging

```bash
# Static analysis — compile with full warnings
gcc -Wall -Wextra -Wpedantic -g -o gateway gateway.c -lpthread

# List all running threads
ps -eLf | grep gateway

# Check for race conditions and thread errors
valgrind --tool=helgrind --trace-children=yes ./gateway
```

## Mock Hardware Protocol

**I2C** (`/tmp/virt_dev_i2c`) — one ASCII line per sample:
```
0x48 25.0C
```

**SPI** (`/tmp/virt_dev_spi`) — one hex frame per sample (start, x, y, z, checksum):
```
0xAA 0x12 0x34 0x56 0xE0
```
Checksum = `start XOR x XOR y XOR z`. Frames that fail this check are silently dropped.
