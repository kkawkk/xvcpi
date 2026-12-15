/*
 * Description: Xilinx Virtual Cable Server for Raspberry Pi
 *
 * See Licensing information at End of File.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <fcntl.h>
#include <sys/mman.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <getopt.h>
#include <pigpio.h>
#include <signal.h>

#define ERROR_JTAG_INIT_FAILED -1
#define ERROR_OK 1

#define INP_GPIO(g) do { gpioSetMode(g, PI_INPUT); } while (0)
#define OUT_GPIO(g) do { gpioSetMode(g, PI_OUTPUT); } while (0)

static uint32_t gpio_xfer(int n, uint32_t tms, uint32_t tdi);
static void gpio_write(int tck, int tms, int tdi);

static int gpio_init(void);

// Pinout
static int tck_gpio = 17;
static int tms_gpio = 4;
static int tdi_gpio = 22;
static int tdo_gpio = 27;

// The same pins as bit masks, for writing several of them at once
static uint32_t tck_mask, tms_mask, tdi_mask, data_mask;
// TMS and TDI as they are on the pins now (bits of data_mask), so unchanged ones are not rewritten
static uint32_t data_now;

//
// Two ways to drive the pins:
//  standard (default): upstream's code, unchanged: a gpioWrite() per pin and a fixed
//    delay; slow (about 1.1 Mbit/s on a Raspberry Pi 4) but tolerant of poor wiring.
//  fast (-fast, or -d / -s): bank register writes, TCK never switching together with
//    TMS/TDI, a settle read after each change, then the -d delay; with the drive strength
//    set by -s. About 3 times faster, but how fast still works depends on the wiring.
//
static int fast = 0;
#define FAST_DELAY 10    // -fast defaults
#define FAST_STRENGTH 4  // mA
#define STANDARD_DELAY 50 // upstream's jtag_delay

// Busy-wait after each change of the pins in fast mode, in loop iterations (option -d)
static unsigned int jtag_delay = FAST_DELAY;
// GPIO 0..27 drive strength in fast mode, in mA (option -s)
static unsigned int pad_strength = FAST_STRENGTH;
// The drive strength found at startup, and whether it is to be restored on exit
static int pad_strength_found = 0, pad_restore = 0;

//
// Waits after a change of the pins. GPIO register writes are posted: the CPU goes on
// before they reach the pins, so a delay loop alone may run out before the change is even
// on the wire. A read of the GPIO block waits for the earlier writes to complete, so the
// delay counts from the actual change.
//
static inline void settle(void) {
  (void)gpioRead_Bits_0_31();
  for (unsigned int i = 0; i < jtag_delay; i++)
    asm volatile("");
}

static inline void set_data(uint32_t high) {
  if (high != data_now) {
    gpioWrite_Bits_0_31_Clear(data_mask & ~high);
    gpioWrite_Bits_0_31_Set(high);
    data_now = high;
    settle();
  }
}

//
// Clocks out n bits (at most 32), LSB first. TCK and the data lines never change in the
// same write: with them switching together the scan failed at any delay while a design
// was running in the FPGA (crosstalk on the wires). Each bit:
//   TCK falls (the target changes TDO), settle
//   TMS and TDI change if needed, settle
//   TDO is read
//   TCK rises (the target samples TMS and TDI), settle
//
static uint32_t fast_xfer(int n, uint32_t tms, uint32_t tdi) {
  uint32_t tdo = 0;

  for (int i = 0; i < n; i++) {
    gpioWrite_Bits_0_31_Clear(tck_mask);
    settle();
    set_data((tms & 1 ? tms_mask : 0) | (tdi & 1 ? tdi_mask : 0));
    tdo |= ((gpioRead_Bits_0_31() >> tdo_gpio) & 1) << i;
    gpioWrite_Bits_0_31_Set(tck_mask);
    settle();
    tms >>= 1;
    tdi >>= 1;
  }
  return tdo;
}

// Sets the pins in the same order: a falling TCK before the data, a rising one after.
static void fast_write(int tck, int tms, int tdi) {
  if (!tck) {
    gpioWrite_Bits_0_31_Clear(tck_mask);
    settle();
  }
  set_data((tms ? tms_mask : 0) | (tdi ? tdi_mask : 0));
  if (tck) {
    gpioWrite_Bits_0_31_Set(tck_mask);
    settle();
  }
}

// Upstream's code: each gpioWrite() also sets the pin mode (a read-modify-write of the
// function select register), which spaces the pin changes out.
static void standard_write(int tck, int tms, int tdi) {
  gpioWrite(tck_gpio, tck);
  gpioWrite(tms_gpio, tms);
  gpioWrite(tdi_gpio, tdi);

  for (unsigned int i = 0; i < STANDARD_DELAY; i++)
    asm volatile("");
}

static uint32_t standard_xfer(int n, uint32_t tms, uint32_t tdi) {
  uint32_t tdo = 0;

  for (int i = 0; i < n; i++) {
    standard_write(0, tms & 1, tdi & 1);
    tdo |= gpioRead(tdo_gpio) << i;
    standard_write(1, tms & 1, tdi & 1);
    tms >>= 1;
    tdi >>= 1;
  }
  return tdo;
}

static uint32_t gpio_xfer(int n, uint32_t tms, uint32_t tdi) {
  return fast ? fast_xfer(n, tms, tdi) : standard_xfer(n, tms, tdi);
}

static void gpio_write(int tck, int tms, int tdi) {
  if (fast)
    fast_write(tck, tms, tdi);
  else
    standard_write(tck, tms, tdi);
}

// Puts the drive strength back as it was (the setting outlives the program otherwise)
// and releases the GPIOs.
static void gpio_close(void) {
  if (pad_restore)
    gpioSetPad(0, pad_strength_found);
  gpioTerminate();
}

// Ctrl+C: release the GPIOs and quit. Returning instead would leave the program running
// with pigpio shut down, so every following gpioWrite() would fail and log an error.
static void stop_running(int sig) {
  (void)sig;
  gpio_close();
  _exit(0);
}

static int gpio_init(void) {
  if (gpioInitialise() < 0) {
    return ERROR_JTAG_INIT_FAILED;
  }

  gpioSetSignalFunc(SIGINT, stop_running);
  gpioSetSignalFunc(SIGTERM, stop_running);

  tck_mask = 1u << tck_gpio;
  tms_mask = 1u << tms_gpio;
  tdi_mask = 1u << tdi_gpio;
  data_mask = tms_mask | tdi_mask;

  // Pad 0 is GPIO 0..27; a lower drive strength gives slower edges, less ringing
  pad_strength_found = gpioGetPad(0);
  if (fast) {
    if (gpioSetPad(0, pad_strength) != 0)
      fprintf(stderr, "could not set the drive strength to %u mA\n", pad_strength);
    else
      pad_restore = pad_strength_found > 0 && (unsigned)pad_strength_found != pad_strength;
  }

  INP_GPIO(tdo_gpio);

  gpioWrite(tdi_gpio, 0);
  gpioWrite(tck_gpio, 0);
  gpioWrite(tms_gpio, 1);
  data_now = tms_mask;

  OUT_GPIO(tdi_gpio);
  OUT_GPIO(tck_gpio);
  OUT_GPIO(tms_gpio);

  return ERROR_OK;
}

static int verbose = 0;

//
// Transfer statistics, printed when a client disconnects (end of a Vivado session), to
// show where the time goes: waiting for the client between shifts (network round trip
// plus Vivado's own work), receiving shift data, clocking it out on the GPIOs, or
// sending the result back.
//
#define SIZE_BUCKETS 20 // shift sizes grouped by powers of two, in bits
static struct {
  struct timespec start;
  unsigned long shifts, other_cmds;
  unsigned long long bits;
  unsigned long size_count[SIZE_BUCKETS];
  unsigned long long size_bits[SIZE_BUCKETS];
  double wait, recv, gpio, send; // seconds
  int tck_period;                // last period asked for by settck, in ns
} stats;

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}

static void stats_reset(void) {
  memset(&stats, 0, sizeof stats);
  clock_gettime(CLOCK_MONOTONIC, &stats.start);
}

static void stats_print(void) {
  double total = now() - (stats.start.tv_sec + stats.start.tv_nsec * 1e-9);
  if (stats.shifts == 0)
    return;
  fprintf(stderr, "\n--- transfer statistics ---\n");
  fprintf(stderr, "connection time   : %8.2f s\n", total);
  fprintf(stderr, "shifts            : %8lu (%lu other commands)\n", stats.shifts, stats.other_cmds);
  fprintf(stderr, "bits shifted      : %8llu (%.2f MB of TDI data, %.0f bits/shift on average)\n", stats.bits,
          stats.bits / 8e6, (double)stats.bits / stats.shifts);
  fprintf(stderr, "TCK period asked  : %8d ns (ignored)\n", stats.tck_period);
  fprintf(stderr, "time waiting      : %8.2f s %5.1f%%  for the next command (round trip + Vivado)\n", stats.wait,
          100 * stats.wait / total);
  fprintf(stderr, "time receiving    : %8.2f s %5.1f%%  shift data\n", stats.recv, 100 * stats.recv / total);
  fprintf(stderr, "time on GPIO      : %8.2f s %5.1f%%  -> %.0f kbit/s while shifting\n", stats.gpio,
          100 * stats.gpio / total, stats.gpio > 0 ? stats.bits / stats.gpio / 1e3 : 0);
  fprintf(stderr, "time sending      : %8.2f s %5.1f%%  results\n", stats.send, 100 * stats.send / total);
  double rest = total - stats.wait - stats.recv - stats.gpio - stats.send;
  fprintf(stderr, "time elsewhere    : %8.2f s %5.1f%%  (idle between commands outside a shift run)\n", rest,
          100 * rest / total);
  fprintf(stderr, "average per shift : %8.1f us waiting, %.1f us on GPIO\n", 1e6 * stats.wait / stats.shifts,
          1e6 * stats.gpio / stats.shifts);
  fprintf(stderr, "shift sizes (bits)       count          bits   share of bits\n");
  for (int b = 0; b < SIZE_BUCKETS; b++)
    if (stats.size_count[b])
      fprintf(stderr, "  %7u..%-7u %10lu %13llu %7.1f%%\n", b ? 1u << (b - 1) : 0, (1u << b) - 1,
              stats.size_count[b], stats.size_bits[b], 100.0 * stats.size_bits[b] / stats.bits);
  fprintf(stderr, "---------------------------\n");
}

//
// Largest shift accepted: the XVC protocol calls it the vector length, in bytes.
// Vivado splits its JTAG traffic into shifts of at most this size, and each shift is
// one network round trip, so a bigger vector means fewer round trips (this matters
// most for indirect SPI flash programming). The buffers hold twice this (TMS and TDI
// each up to XVC_VECTOR_LEN bytes), so the server is safe whether a client reads the
// number as bytes per vector or for both together.
//
#define XVC_VECTOR_LEN 32768
#define STR(x) #x
#define XSTR(x) STR(x)
static unsigned char buffer[2 * XVC_VECTOR_LEN], result[XVC_VECTOR_LEN];

static int sread(int fd, void *target, int len) {
  unsigned char *t = target;
  while (len) {
    int r = read(fd, t, len);
    if (r <= 0)
      return r;
    t += r;
    len -= r;
  }
  return 1;
}

int handle_data(int fd) {
  const char xvcInfo[] = "xvcServer_v1.0:" XSTR(XVC_VECTOR_LEN) "\n";

  do {
    char cmd[16];
    memset(cmd, 0, 16);

    double t0 = now();
    if (sread(fd, cmd, 2) != 1)
      return 1;
    double t1 = now();
    stats.wait += t1 - t0;

    if (memcmp(cmd, "ge", 2) == 0) {
      if (sread(fd, cmd, 6) != 1)
        return 1;
      stats.other_cmds++;
      memcpy(result, xvcInfo, strlen(xvcInfo));
      if (write(fd, result, strlen(xvcInfo)) != strlen(xvcInfo)) {
        perror("write");
        return 1;
      }
      if (verbose) {
        printf("%u : Received command: 'getinfo'\n", (int)time(NULL));
        printf("\t Replied with %s\n", xvcInfo);
      }
      break;
    } else if (memcmp(cmd, "se", 2) == 0) {
      if (sread(fd, cmd, 9) != 1)
        return 1;
      stats.other_cmds++;
      memcpy(&stats.tck_period, cmd + 5, 4);
      memcpy(result, cmd + 5, 4);
      if (write(fd, result, 4) != 4) {
        perror("write");
        return 1;
      }
      if (verbose) {
        printf("%u : Received command: 'settck'\n", (int)time(NULL));
        printf("\t Replied with '%.*s'\n\n", 4, cmd + 5);
      }
      break;
    } else if (memcmp(cmd, "sh", 2) == 0) {
      if (sread(fd, cmd, 4) != 1)
        return 1;
      if (verbose) {
        printf("%u : Received command: 'shift'\n", (int)time(NULL));
      }
    } else {
      fprintf(stderr, "invalid cmd '%s'\n", cmd);
      return 1;
    }

    int len;
    if (sread(fd, &len, 4) != 1) {
      fprintf(stderr, "reading length failed\n");
      return 1;
    }

    // Check len before using it: a negative or huge value would overflow nr_bytes.
    if (len < 0 || len > (int)sizeof(result) * 8) {
      fprintf(stderr, "bad shift length %d (max %d bits)\n", len, (int)sizeof(result) * 8);
      return 1;
    }
    int nr_bytes = (len + 7) / 8;

    if (sread(fd, buffer, nr_bytes * 2) != 1) {
      fprintf(stderr, "reading data failed\n");
      return 1;
    }
    memset(result, 0, nr_bytes);
    double t2 = now();
    stats.recv += t2 - t1;

    if (verbose) {
      printf("\tNumber of Bits  : %d\n", len);
      printf("\tNumber of Bytes : %d \n", nr_bytes);
      printf("\n");
    }

    gpio_write(0, 1, 1);

    // 32 bits at a time; the last chunk clocks only the bits that are left (before, a
    // length of 25..31 bits mod 32 got a whole 4 bytes, so up to 7 extra TCK cycles)
    for (int byteIndex = 0, bitsLeft = len; bitsLeft > 0; byteIndex += 4, bitsLeft -= 32) {
      int bits = bitsLeft < 32 ? bitsLeft : 32;
      int bytes = (bits + 7) / 8;
      uint32_t tms = 0, tdi = 0, tdo;
      memcpy(&tms, &buffer[byteIndex], bytes);
      memcpy(&tdi, &buffer[byteIndex + nr_bytes], bytes);
      tdo = gpio_xfer(bits, tms, tdi);
      memcpy(&result[byteIndex], &tdo, bytes);
      if (verbose) {
        printf("LEN : 0x%08x\n", bits);
        printf("TMS : 0x%08x\n", tms);
        printf("TDI : 0x%08x\n", tdi);
        printf("TDO : 0x%08x\n", tdo);
      }
    }

    gpio_write(0, 1, 0);
    double t3 = now();

    if (write(fd, result, nr_bytes) != nr_bytes) {
      perror("write");
      return 1;
    }

    int bucket = 0;
    while (bucket < SIZE_BUCKETS - 1 && (len >> bucket) != 0)
      bucket++;
    stats.shifts++;
    stats.bits += len;
    stats.size_count[bucket]++;
    stats.size_bits[bucket] += len;
    stats.gpio += t3 - t2;
    stats.send += now() - t3;

  } while (1);
  /* Note: Need to fix JTAG state updates, until then no exit is allowed */
  return 0;
}

int main(int argc, char **argv) {
  int i;
  int s;
  int c;

  struct sockaddr_in address;

  opterr = 0;

  // getopt_long_only, so that -fast works with one dash as well as --fast and -f
  static const struct option long_options[] = {{"fast", no_argument, 0, 'f'}, {0, 0, 0, 0}};
  while ((c = getopt_long_only(argc, argv, "vfc:m:i:o:d:s:", long_options, 0)) != -1)
    switch (c) {
    case 'f':
      fast = 1;
      break;
    case 'v':
      verbose = 1;
      break;
    case 'c':
      tck_gpio = atoi(optarg);
      break;
    case 'm':
      tms_gpio = atoi(optarg);
      break;
    case 'i':
      tdi_gpio = atoi(optarg);
      break;
    case 'o':
      tdo_gpio = atoi(optarg);
      break;
    case 'd':
      fast = 1;
      jtag_delay = atoi(optarg);
      break;
    case 's':
      fast = 1;
      pad_strength = atoi(optarg);
      if (pad_strength < 1 || pad_strength > 16) {
        fprintf(stderr, "drive strength must be 1..16 mA\n");
        return 1;
      }
      break;
    default:
      fprintf(stderr, "usage: %s [-v] [-c 0~31] [-m 0~31] [-i 0~31] [-o 0~31] [-fast] [-d delay] [-s 1~16 mA]\n"
                      "  -fast: faster GPIO, as -d %d -s %d; -d or -s alone also select it\n",
              *argv, FAST_DELAY, FAST_STRENGTH);
      return 1;
    }
  if (optind < argc) {
    fprintf(stderr, "unexpected argument '%s'\n", argv[optind]);
    return 1;
  }

  int pins[] = {tck_gpio, tms_gpio, tdi_gpio, tdo_gpio};
  for (unsigned p = 0; p < sizeof pins / sizeof *pins; p++)
    if (pins[p] < 0 || pins[p] > 31) {
      fprintf(stderr, "GPIO %d out of range: the pins must be 0..31\n", pins[p]);
      return 1;
    }

  if (gpio_init() < 1) {
    fprintf(stderr, "Failed in gpio_init()\n");
    return -1;
  }

  fprintf(stderr, "XVCPI initialized with: \n");
  fprintf(stderr, "  tck:gpio[%d], tms:gpio[%d], tdi:gpio[%d], tdo:gpio[%d]\n", tck_gpio, tms_gpio, tdi_gpio, tdo_gpio);
  if (fast)
    fprintf(stderr, "  fast GPIO: delay %u, drive strength %u mA (was %d mA%s)\n", jtag_delay, pad_strength,
            pad_strength_found, pad_restore ? ", restored on exit" : "");
  else
    fprintf(stderr, "  standard GPIO (upstream timing), drive strength %d mA\n", pad_strength_found);

  s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) {
    perror("socket");
    gpio_close();
    return 1;
  }
  i = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &i, sizeof i);
  address.sin_addr.s_addr = INADDR_ANY;
  address.sin_port = htons(2542);
  address.sin_family = AF_INET;

  if (bind(s, (struct sockaddr *)&address, sizeof(address)) < 0) {
    perror("bind");
    gpio_close();
    return 1;
  }

  if (listen(s, 0) < 0) {
    perror("listen");
    gpio_close();
    return 1;
  }

  fd_set conn;
  int maxfd = 0;

  FD_ZERO(&conn);
  FD_SET(s, &conn);

  maxfd = s;

  while (1) {
    fd_set read = conn, except = conn;
    int fd;

    if (select(maxfd + 1, &read, 0, &except, 0) < 0) {
      perror("select");
      break;
    }

    for (fd = 0; fd <= maxfd; ++fd) {
      if (FD_ISSET(fd, &read)) {
        if (fd == s) {
          int newfd;
          socklen_t nsize = sizeof(address);

          newfd = accept(s, (struct sockaddr *)&address, &nsize);
          if (verbose)
            printf("connection accepted - fd %d\n", newfd);
          if (newfd < 0) {
            perror("accept");
          } else {
            int flag = 1;
            int optResult = setsockopt(newfd, IPPROTO_TCP, TCP_NODELAY, (char *)&flag, sizeof(int));
            if (optResult < 0)
              perror("TCP_NODELAY error");
            stats_reset();
            if (newfd > maxfd) {
              maxfd = newfd;
            }
            FD_SET(newfd, &conn);
          }
        } else if (handle_data(fd)) {
          if (verbose)
            printf("connection closed - fd %d\n", fd);
          stats_print();
          close(fd);
          FD_CLR(fd, &conn);
        }
      } else if (FD_ISSET(fd, &except)) {
        if (verbose)
          printf("connection aborted - fd %d\n", fd);
        stats_print();
        close(fd);
        FD_CLR(fd, &conn);
        if (fd == s)
          break;
      }
    }
  }

  gpio_close();
  return 0;
}

/*
 * This work, "xvcpi.c", is a derivative of "xvcServer.c" (https://github.com/Xilinx/XilinxVirtualCable)
 * by Avnet and is used by Xilinx for XAPP1251.
 *
 * "xvcServer.c" is licensed under CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)
 * by Avnet and is used by Xilinx for XAPP1251.
 *
 * "xvcServer.c", is a derivative of "xvcd.c" (https://github.com/tmbinc/xvcd)
 * by tmbinc, used under CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/).
 *
 * Portions of "xvcpi.c" are derived from OpenOCD (http://openocd.org)
 *
 * "xvcpi.c" is licensed under CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)
 * by Derek Mulcahy.*
 */
