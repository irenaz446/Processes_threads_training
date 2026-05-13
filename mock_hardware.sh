#!/bin/bash

# ==============================================================================
#               HARDWARE SIMULATION MOCK
#  Simulates I2C and SPI devices via Named Pipes (FIFOs)
# ==============================================================================

I2C_PIPE="/tmp/virt_dev_i2c"
SPI_PIPE="/tmp/virt_dev_spi"

# Initialize PIDs to 0 to prevent errors if we exit early
I2C_PID=0
SPI_PID=0

# cleanup_pipes: Removes pipes on exit so we don't get "File exists" errors later
cleanup_pipes() {
    echo -e "\n[MOCK] Shutting down hardware simulation..."
    
    # Kill the background data generation loops
    if [ $I2C_PID -ne 0 ]; then kill $I2C_PID 2>/dev/null; fi
    if [ $SPI_PID -ne 0 ]; then kill $SPI_PID 2>/dev/null; fi
    
    # Close the persistent file descriptors
    exec 3>&-
    exec 4>&-
    rm -f "$I2C_PIPE" "$SPI_PIPE"
    exit 0
}

# Trap Ctrl+C (SIGINT) and Script Exit to run cleanup
trap cleanup_pipes SIGINT EXIT

# 1. Setup Phase: Create the "Device Nodes"
# ------------------------------------------------------------------------------
echo "[MOCK] Initializing Virtual Hardware Bus..."

if [[ ! -p "$I2C_PIPE" ]]; then
    mkfifo "$I2C_PIPE"
    echo "[MOCK] Created I2C interface at $I2C_PIPE"
fi

if [[ ! -p "$SPI_PIPE" ]]; then
    mkfifo "$SPI_PIPE"
    echo "[MOCK] Created SPI interface at $SPI_PIPE"
fi

# OPEN PIPES PERSISTENTLY to prevent EOF when the C program reads.
# FD 3 -> I2C, FD 4 -> SPI.
exec 3<> "$I2C_PIPE"
exec 4<> "$SPI_PIPE"

echo "[MOCK] Hardware active. Waiting for processes to connect..."


# 2. Simulation Loop
# ------------------------------------------------------------------------------
# We run two parallel loops in the background to simulate independent devices.
# We direct stderr to /dev/null to hide "Broken Pipe" errors when threads 
# aren't reading (simulating disconnected hardware).

# --- I2C DEVICE: Virtual Temperature Sensor (Addr: 0x48) ---
(
    base_temp=25
    while true; do
        # Create a fluctuating temperature (25 +/- random amount)
        # $RANDOM returns 0-32767. We use modulo to get small variances.
        variance=$((RANDOM % 5))
        current_temp=$((base_temp + variance))
        
        # Format: [ADDR_HEX] [DATA_DECIMAL]
        # Real I2C often sends a Start Bit + Address + Data.
        # We simulate this packet structure.
        packet="0x48 ${current_temp}.0C"
        
        # Write to pipe via FD 3. This keeps the pipe open continuously.
        # We wrap in a check to prevent script crash if reader disconnects.
        if echo "$packet" >&3; then
             # Only sleep if write succeeded (simulating sensor sample rate ~2Hz)
             sleep 0.5
        else
            # If write failed (no reader), wait a bit before retrying
            sleep 1
        fi
    done
) &  # Run in background
I2C_PID=$!


# --- SPI DEVICE: Virtual Accelerometer (X, Y, Z Axis Raw Data) ---
(
    # Protocol: [START 0xAA] [X] [Y] [Z] [CHECKSUM]
    START_BYTE=0xAA

    while true; do
        # 1. Generate Raw Data (0-255)
        val_x=$((RANDOM % 256))
        val_y=$((RANDOM % 256))
        val_z=$((RANDOM % 256))

        # 2. Calculate XOR Checksum
        checksum=$(( START_BYTE ^ val_x ^ val_y ^ val_z ))

        # 3. Format as Hex String for the pipe
        # We use printf to ensure everything looks like "0x0A" not "0xA"
        frame=$(printf "0x%02X 0x%02X 0x%02X 0x%02X 0x%02X" \
                $START_BYTE $val_x $val_y $val_z $checksum)
        
        # 4. Write to pipe via FD 4.
        if echo "$frame" >&4; then
            sleep 0.1
        else
            sleep 1
        fi
    done
) & # Run in background
SPI_PID=$!

# 3. Keep the script alive
# ------------------------------------------------------------------------------
# The background loops are running. We wait here so the script doesn't exit.
wait
