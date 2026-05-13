/*
 * gateway.c - Multi-process, multi-threaded embedded Linux gateway
 *
 * Architecture:
 *   Parent Process (Process A): I2C Manager
 *     - Thread 1: Reads temperature from /tmp/virt_dev_i2c
 *     - Thread 2: Logs temperature to temp_history.log every 2s
 *
 *   Child Process (Process B): SPI Manager
 *     - Thread 1: Reads accelerometer hex frame from /tmp/virt_dev_spi
 *     - Thread 2: Logs x,y,z to spi_data.csv every 1s
 *
 * Build:
 *   gcc -Wall -Wextra -Wpedantic -g -o gateway gateway.c -lpthread
 *
 * Run mock hardware first:
 *   bash mock_hardware.sh
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>

/* ─────────────────────────────────────────────────
 * I2C / Process A shared state
 * ───────────────────────────────────────────────── */
#define I2C_DEV       "/tmp/virt_dev_i2c"
#define I2C_LOG       "temp_history.log"
#define I2C_ADDR      "0x48"
#define TEMP_BUF_SIZE 32

static char             i2c_shared_buf[TEMP_BUF_SIZE];
static pthread_mutex_t  i2c_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t i2c_running = 1;

/* ─────────────────────────────────────────────────
 * SPI / Process B shared state
 * ───────────────────────────────────────────────── */
#define SPI_DEV  "/tmp/virt_dev_spi"
#define SPI_LOG  "spi_data.csv"

typedef struct {
    int x, y, z;
} accel_t;

static accel_t          spi_shared;
static pthread_mutex_t  spi_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t spi_running = 1;

/* ═══════════════════════════════════════════════════
 * Signal handlers
 * ═══════════════════════════════════════════════════ */
static void i2c_signal_handler(int sig)
{
    if (sig == SIGINT || sig == SIGPIPE) {
        i2c_running = 0;
    }
}

static void spi_signal_handler(int sig)
{
    if (sig == SIGINT || sig == SIGPIPE) {
        spi_running = 0;
    }
}

/* ═══════════════════════════════════════════════════
 * PROCESS A – I2C threads
 * ═══════════════════════════════════════════════════ */

/*
 * Thread 1 – I2C Reader
 * Reads lines from the pipe, validates the 0x48 address prefix,
 * then copies the temperature value into the shared buffer.
 */
static void *i2c_reader_thread(void *arg)
{
    (void)arg;

    FILE *dev = fopen(I2C_DEV, "r");
    if (!dev) {
        perror("[I2C Reader] fopen " I2C_DEV);
        pthread_exit(NULL);
    }

    char line[64];

    printf("[I2C Reader] started, reading from %s\n", I2C_DEV);

    while (i2c_running) {
        /* Blocks until a line is available from the FIFO */
        if (!fgets(line, sizeof(line), dev)) {
            if (feof(dev)) {
                fprintf(stderr, "[I2C Reader] EOF – pipe closed\n");
                i2c_running = 0;
                break;
            }
            if (errno == EINTR) continue;
            perror("[I2C Reader] fgets");
            break;
        }

        /* Remove trailing newline */
        line[strcspn(line, "\r\n")] = '\0';

        /* Validate address prefix "0x48" */
        if (strncmp(line, I2C_ADDR, strlen(I2C_ADDR)) != 0) {
            fprintf(stderr, "[I2C Reader] Unknown address, skipping: %s\n", line);
            continue;
        }

        /* Extract value after the address + space, e.g. "0x48 23.5C" */
        const char *value = line + strlen(I2C_ADDR);
        while (*value == ' ' || *value == ':') value++;  /* skip separators */

        pthread_mutex_lock(&i2c_mutex);
        strncpy(i2c_shared_buf, value, TEMP_BUF_SIZE - 1);
        i2c_shared_buf[TEMP_BUF_SIZE - 1] = '\0';
        pthread_mutex_unlock(&i2c_mutex);

        printf("[I2C Reader] updated buffer: %s\n", i2c_shared_buf);
    }

    fclose(dev);
    printf("[I2C Reader] exiting\n");
    pthread_exit(NULL);
}

/*
 * Thread 2 – I2C Logger
 * Every 2 seconds takes a snapshot of the shared buffer and
 * appends it to temp_history.log.
 */
static void *i2c_logger_thread(void *arg)
{
    (void)arg;

    FILE *log = fopen(I2C_LOG, "a");
    if (!log) {
        perror("[I2C Logger] fopen " I2C_LOG);
        pthread_exit(NULL);
    }

    char snapshot[TEMP_BUF_SIZE];

    printf("[I2C Logger] started, logging to %s every 2s\n", I2C_LOG);

    while (i2c_running) {
        sleep(2);

        pthread_mutex_lock(&i2c_mutex);
        strncpy(snapshot, i2c_shared_buf, TEMP_BUF_SIZE);
        pthread_mutex_unlock(&i2c_mutex);

        if (snapshot[0] == '\0') {
            printf("[I2C Logger] buffer empty, skipping\n");
            continue;
        }

        fprintf(log, "%s\n", snapshot);
        fflush(log);
        printf("[I2C Logger] logged: %s\n", snapshot);
    }

    fclose(log);
    printf("[I2C Logger] exiting\n");
    pthread_exit(NULL);
}

/* ═══════════════════════════════════════════════════
 * PROCESS B – SPI threads
 * ═══════════════════════════════════════════════════ */

/*
 * Thread 1 – SPI Reader
 * Reads a 5-byte hex frame: start, x, y, z, checksum.
 * Validates XOR checksum (start ^ x ^ y ^ z == checksum).
 * On success updates the shared accel_t struct.
 *
 * Expected pipe format (one frame per line, hex values):
 *   "<start_hex> <x_hex> <y_hex> <z_hex> <checksum_hex>"
 * e.g.  "AA 12 34 56 E0"
 */
static void *spi_reader_thread(void *arg)
{
    (void)arg;

    FILE *dev = fopen(SPI_DEV, "r");
    if (!dev) {
        perror("[SPI Reader] fopen " SPI_DEV);
        pthread_exit(NULL);
    }

    char line[64];

    printf("[SPI Reader] started, reading from %s\n", SPI_DEV);

    while (spi_running) {
        if (!fgets(line, sizeof(line), dev)) {
            if (feof(dev)) {
                fprintf(stderr, "[SPI Reader] EOF – pipe closed\n");
                spi_running = 0;
                break;
            }
            if (errno == EINTR) continue;
            perror("[SPI Reader] fgets");
            break;
        }

        line[strcspn(line, "\r\n")] = '\0';

        unsigned int start_b, x_b, y_b, z_b, chk_b;
        if (sscanf(line, "%x %x %x %x %x",
                   &start_b, &x_b, &y_b, &z_b, &chk_b) != 5) {
            fprintf(stderr, "[SPI Reader] malformed frame: %s\n", line);
            continue;
        }

        /* Validate checksum */
        unsigned int expected_chk = start_b ^ x_b ^ y_b ^ z_b;
        if (expected_chk != chk_b) {
            fprintf(stderr,
                    "[SPI Reader] checksum FAIL (got 0x%02X, expected 0x%02X): %s\n",
                    chk_b, expected_chk, line);
            continue;
        }

        /* Valid frame – update shared struct */
        pthread_mutex_lock(&spi_mutex);
        spi_shared.x = (int)x_b;
        spi_shared.y = (int)y_b;
        spi_shared.z = (int)z_b;
        pthread_mutex_unlock(&spi_mutex);

        printf("[SPI Reader] updated accel: x=%d y=%d z=%d\n",
               (int)x_b, (int)y_b, (int)z_b);
    }

    fclose(dev);
    printf("[SPI Reader] exiting\n");
    pthread_exit(NULL);
}

/*
 * Thread 2 – SPI Logger
 * Every 1 second takes a snapshot of the shared struct and
 * appends x,y,z to spi_data.csv.
 */
static void *spi_logger_thread(void *arg)
{
    (void)arg;

    FILE *log = fopen(SPI_LOG, "a");
    if (!log) {
        perror("[SPI Logger] fopen " SPI_LOG);
        pthread_exit(NULL);
    }

    /* Write CSV header if the file is empty */
    fseek(log, 0, SEEK_END);
    if (ftell(log) == 0) {
        fprintf(log, "x,y,z\n");
    }

    accel_t snap;

    printf("[SPI Logger] started, logging to %s every 1s\n", SPI_LOG);

    while (spi_running) {
        sleep(1);

        pthread_mutex_lock(&spi_mutex);
        snap = spi_shared;
        pthread_mutex_unlock(&spi_mutex);

        fprintf(log, "%d,%d,%d\n", snap.x, snap.y, snap.z);
        fflush(log);
        printf("[SPI Logger] logged: x=%d y=%d z=%d\n",
               snap.x, snap.y, snap.z);
    }

    fclose(log);
    printf("[SPI Logger] exiting\n");
    pthread_exit(NULL);
}

/* ═══════════════════════════════════════════════════
 * Process entry points
 * ═══════════════════════════════════════════════════ */

/* Process A: I2C Manager */
static void run_i2c_process(void)
{
    printf("[Process A] I2C Manager started (PID %d)\n", getpid());

    /* Install signal handlers */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = i2c_signal_handler;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGPIPE, &sa, NULL);

    /* Initialise shared buffer */
    memset(i2c_shared_buf, 0, sizeof(i2c_shared_buf));

    pthread_t reader, logger;

    if (pthread_create(&reader, NULL, i2c_reader_thread, NULL) != 0) {
        perror("[Process A] pthread_create reader");
        exit(EXIT_FAILURE);
    }
    if (pthread_create(&logger, NULL, i2c_logger_thread, NULL) != 0) {
        perror("[Process A] pthread_create logger");
        exit(EXIT_FAILURE);
    }

    pthread_join(reader, NULL);
    pthread_join(logger, NULL);

    pthread_mutex_destroy(&i2c_mutex);
    printf("[Process A] I2C Manager exiting\n");
    exit(EXIT_SUCCESS);
}

/* Process B: SPI Manager */
static void run_spi_process(void)
{
    printf("[Process B] SPI Manager started (PID %d)\n", getpid());

    /* Install signal handlers */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = spi_signal_handler;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGPIPE, &sa, NULL);

    /* Initialise shared struct */
    memset(&spi_shared, 0, sizeof(spi_shared));

    pthread_t reader, logger;

    if (pthread_create(&reader, NULL, spi_reader_thread, NULL) != 0) {
        perror("[Process B] pthread_create reader");
        exit(EXIT_FAILURE);
    }
    if (pthread_create(&logger, NULL, spi_logger_thread, NULL) != 0) {
        perror("[Process B] pthread_create logger");
        exit(EXIT_FAILURE);
    }

    pthread_join(reader, NULL);
    pthread_join(logger, NULL);

    pthread_mutex_destroy(&spi_mutex);
    printf("[Process B] SPI Manager exiting\n");
    exit(EXIT_SUCCESS);
}

/* ═══════════════════════════════════════════════════
 * main – fork into two processes
 * ═══════════════════════════════════════════════════ */
int main(void)
{
    printf("[Main] Gateway starting (PID %d)\n", getpid());

    pid_t spi_pid = fork();

    if (spi_pid < 0) {
        perror("[Main] fork failed");
        return EXIT_FAILURE;
    }

    if (spi_pid == 0) {
        /* ── Child: Process B – SPI ── */
        run_spi_process();
        /* never reached */
        return EXIT_SUCCESS;
    }

    /* ── Parent: Process A – I2C ── */
    run_i2c_process();

    /* Wait for the SPI child when I2C finishes */
    int status;
    waitpid(spi_pid, &status, 0);
    printf("[Main] SPI child exited with status %d\n",
           WIFEXITED(status) ? WEXITSTATUS(status) : -1);

    return EXIT_SUCCESS;
}
