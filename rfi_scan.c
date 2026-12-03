/*
 * rfi_scan - RFI directional scanner (Elecraft K4 + Green Heron RT-21)
 *
 * Cross-platform: Linux, macOS, Windows (MinGW-w64 / MSYS2).
 *   - Rotor serial port: libserialport (https://sigrok.org/wiki/Libserialport)
 *   - K4 TCP connection: BSD sockets / Winsock behind a small shim
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <libserialport.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  typedef SOCKET socket_t;
  #define BAD_SOCKET INVALID_SOCKET
  #define close_socket closesocket
#else
  #include <unistd.h>
  #include <time.h>
  #include <sys/types.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <netdb.h>
  typedef int socket_t;
  #define BAD_SOCKET (-1)
  #define close_socket close
#endif

#ifndef MSG_NOSIGNAL
  #define MSG_NOSIGNAL 0 /* macOS/Windows: no such flag (macOS uses SO_NOSIGPIPE below) */
#endif

#define ROTOR_DELAY 5000000 /* Wait time for rotor to settle down in microsec (5 sec; in microsec) */
#define RADIO_DELAY 500000  /* Wait time between sample reads from the radio (0.5 sec; in microsec) */
#define RADIO_TIMEOUT 120   /* in units of RADIO_DELAY cycles */
#define SAMPLE_DELAY 100000 /* Delay between taking samples (100 ms; in microseconds) */

#define SERIAL_READ_TIMEOUT_MS 1000 /* per-byte timeout on the rotor port */
#define SOCKET_READ_TIMEOUT_MS 2000 /* per-recv timeout on the K4 socket */

/* ------------------------------------------------------------------ */
/* Portability helpers                                                 */
/* ------------------------------------------------------------------ */

/* Sleep for the given number of microseconds */
static void sleep_us(unsigned long us) {
#ifdef _WIN32
  /* Sleep() has millisecond granularity; round up so we never sleep too little */
  Sleep((DWORD)((us + 999) / 1000));
#else
  struct timespec ts;
  ts.tv_sec = us / 1000000UL;
  ts.tv_nsec = (long)(us % 1000000UL) * 1000L;
  while (nanosleep(&ts, &ts) != 0) {
    /* retry with remaining time if interrupted by a signal */
  }
#endif
}

/* One-time network stack init (needed on Windows only) */
static int net_init(void) {
#ifdef _WIN32
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    fprintf(stderr, "Error: WSAStartup failed.\n");
    return -1;
  }
#endif
  return 0;
}

static void net_cleanup(void) {
#ifdef _WIN32
  WSACleanup();
#endif
}

static void print_socket_error(const char *msg) {
#ifdef _WIN32
  fprintf(stderr, "%s (Winsock error %d)\n", msg, WSAGetLastError());
#else
  perror(msg);
#endif
}

/* ------------------------------------------------------------------ */
/* Elecraft K4 over TCP/IP (default port is 9200)                      */
/* ------------------------------------------------------------------ */

static socket_t open_tcp_socket(const char *host, int port) {

  socket_t sock;
  struct addrinfo hints;
  struct addrinfo *res;
  struct addrinfo *rp;
  char port_str[16];
  int rc;

#ifdef _WIN32
  DWORD tv;
#else
  struct timeval tv;
#endif

  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  snprintf(port_str, sizeof(port_str), "%d", port);

  /* Handles both dotted-quad addresses and hostnames */
  rc = getaddrinfo(host, port_str, &hints, &res);
  if (rc != 0) {
    fprintf(stderr, "Error: Could not resolve K4 hostname/IP '%s'\n", host);
    return BAD_SOCKET;
  }

  sock = BAD_SOCKET;
  for (rp = res; rp != NULL; rp = rp->ai_next) {
    sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (sock == BAD_SOCKET) continue;

    /* Set 2-second receive timeout so recv() never hangs indefinitely */
#ifdef _WIN32
    tv = SOCKET_READ_TIMEOUT_MS; /* Windows wants milliseconds in a DWORD */
#else
    tv.tv_sec = SOCKET_READ_TIMEOUT_MS / 1000;
    tv.tv_usec = (SOCKET_READ_TIMEOUT_MS % 1000) * 1000;
#endif
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));

#ifdef SO_NOSIGPIPE /* macOS: don't die with SIGPIPE if the K4 drops the connection */
    {
      int one = 1;
      setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof(one));
    }
#endif

    if (connect(sock, rp->ai_addr, (int)rp->ai_addrlen) == 0) break;

    close_socket(sock);
    sock = BAD_SOCKET;
  }
  freeaddrinfo(res);

  if (sock == BAD_SOCKET) {
    print_socket_error("Error connecting to Elecraft K4 over TCP/IP");
    return BAD_SOCKET;
  }

  return sock;
}

/* Read from socket until delimiter or timeout */
static int sock_read_until(socket_t sock, char *buf, int max_len, char delim) {

  int idx;
  int n;
  char c;

  idx = 0;
  while (idx < max_len - 1) {
    n = (int)recv(sock, &c, 1, 0);
    if (n > 0) {
      buf[idx++] = c;
      if (c == delim) break;
    } else break;
  }
  buf[idx] = '\0';
  return idx;
}

/* Discard any bytes already waiting in the socket buffer (non-blocking) */
static void sock_drain(socket_t sock) {

  char discard[256];
  fd_set rfds;
  struct timeval tv;
  int n;

  for (;;) {
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    /* First arg is ignored on Windows, must be max fd + 1 elsewhere */
    if (select((int)sock + 1, &rfds, NULL, NULL, &tv) <= 0) break;
    n = (int)recv(sock, discard, sizeof(discard), 0);
    if (n <= 0) break;
  }
}

/* ------------------------------------------------------------------ */
/* Green Heron RT-21 over serial (libserialport)                       */
/* ------------------------------------------------------------------ */

/* Print a libserialport error with context */
static void sp_report(const char *what, enum sp_return rc) {
  char *msg;

  msg = sp_last_error_message();
  fprintf(stderr, "%s: %s (code %d)\n", what, msg ? msg : "unknown error", (int)rc);
  if (msg) sp_free_error_message(msg);
}

/* Open and configure the serial port for the RT-21 (4800 8N1, no flow control) */
static struct sp_port *open_serial(const char *device, int baud) {

  struct sp_port *port;
  enum sp_return rc;

  rc = sp_get_port_by_name(device, &port);
  if (rc != SP_OK) {
    sp_report("Error finding RT-21 serial port", rc);
    return NULL;
  }

  rc = sp_open(port, SP_MODE_READ_WRITE);
  if (rc != SP_OK) {
    sp_report("Error opening RT-21 serial port", rc);
    sp_free_port(port);
    return NULL;
  }

  if ((rc = sp_set_baudrate(port, baud)) != SP_OK ||
      (rc = sp_set_bits(port, 8)) != SP_OK ||
      (rc = sp_set_parity(port, SP_PARITY_NONE)) != SP_OK ||
      (rc = sp_set_stopbits(port, 1)) != SP_OK ||
      (rc = sp_set_flowcontrol(port, SP_FLOWCONTROL_NONE)) != SP_OK) {
    sp_report("Error configuring RT-21 serial port", rc);
    sp_close(port);
    sp_free_port(port);
    return NULL;
  }

  return port;
}

static void close_serial(struct sp_port *port) {
  if (port == NULL) return;
  sp_close(port);
  sp_free_port(port);
}

/* Read from serial port until delimiter or timeout */
static int serial_read_until(struct sp_port *port, char *buf, int max_len, char delim) {

  int idx;
  int n;
  char c;

  idx = 0;
  while (idx < max_len - 1) {
    /* Waits up to the timeout for at least one byte; returns 0 on timeout */
    n = (int)sp_blocking_read_next(port, &c, 1, SERIAL_READ_TIMEOUT_MS);
    if (n > 0) {
      buf[idx++] = c;
      if (c == delim) break;
    } else break;
  }
  buf[idx] = '\0';
  return idx;
}

/* Write a whole command; returns 0 on success, -1 on error */
static int serial_write(struct sp_port *port, const char *cmd) {

  size_t len;
  enum sp_return rc;

  len = strlen(cmd);
  rc = sp_blocking_write(port, cmd, len, 1000);
  if (rc < 0 || (size_t)rc != len) return -1;
  return 0;
}

/* Command Green Heron RT-21 to turn and wait until it arrives */
static void move_rotor_and_wait(struct sp_port *rotor, int target_deg) {

  char cmd[32];
  char resp[64];
  int timeout_cycles;
  int len;
  int current_deg;
  int i;
  int diff;

  target_deg = ((target_deg % 360) + 360) % 360;

  /* DCU-1 command: Set target (AP1xxx;) and execute turn (AM1;) */
  snprintf(cmd, sizeof(cmd), "AP1%03d;AM1;", target_deg);
  sp_flush(rotor, SP_BUF_BOTH);
  if (serial_write(rotor, cmd) < 0) {
    fprintf(stderr, "Error writing to RT-21\n");
    return;
  }

  timeout_cycles = RADIO_TIMEOUT; /* ~60 seconds max wait */
  while (timeout_cycles-- > 0) {
    sleep_us(RADIO_DELAY); /* delay between polls */
    sp_flush(rotor, SP_BUF_INPUT);
    if (serial_write(rotor, "AI1;") < 0) {
      fprintf(stderr, "Error polling RT-21\n");
      return;
    }

    len = serial_read_until(rotor, resp, sizeof(resp), ';');
    if (len > 0) {
      current_deg = -1;
      for (i = 0; i < len; i++) {
        if (isdigit((unsigned char)resp[i])) {
          current_deg = atoi(&resp[i]);
          break;
        }
      }

      if (current_deg >= 0) {
        diff = abs(current_deg - target_deg);
        if (diff > 180) {
          diff = 360 - diff;
        }
        if (diff <= 1) {
          sleep_us(ROTOR_DELAY); /* Brief rotor settle time */
          return;
        }
      }
    }
  }
  printf("Warning: Rotor timed out reaching %d deg.\n", target_deg);
}

/* ------------------------------------------------------------------ */
/* K4 S-meter                                                          */
/* ------------------------------------------------------------------ */

/* Query Elecraft K4 high-res S-meter (SMH;) in dBm over TCP */
static int get_k4_dbm(socket_t k4_sock, double *dbm_out) {

  char resp[128];
  char *p;
  int attempts;
  int len;

  /* Drain any unsolicited traffic sitting in the TCP buffer */
  sock_drain(k4_sock);

  if (send(k4_sock, "SMH;", 4, MSG_NOSIGNAL) < 0) return 0;

  for (attempts = 0; attempts < 5; attempts++) {
    len = sock_read_until(k4_sock, resp, sizeof(resp), ';');
    if (len <= 0) break;
    p = strstr(resp, "SMH");
    if (p != NULL && strlen(p) >= 7) {
      *dbm_out = atof(p + 3);
      return 1;
    }
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void) {

  char k4_ip[128];
  char rotor_port[128];
  char csv_filename[256];
  int k4_tcp_port;
  int start_deg;
  int step_deg;
  int end_deg;
  int num_samples;
  socket_t k4_sock;
  struct sp_port *rotor;
  int max_steps;
  int *headings;
  double *avg_signals;
  double *max_signals;
  int count;
  int deg;
  int norm_deg;
  double sum_dbm;
  double peak_dbm;
  double val;
  int valid_samples;
  int s;
  int i;
  FILE *csv;

  k4_tcp_port = 9200;
  count = 0;

  /* 1. Gather User Inputs */
  printf("Enter Elecraft K4 IP address (e.g., 192.168.1.50): ");
  if (scanf("%127s", k4_ip) != 1) return 1;

  printf("Enter Elecraft K4 TCP port (default 9200): ");
  if (scanf("%d", &k4_tcp_port) != 1) return 1;

  printf("Enter Green Heron RT-21 serial port (e.g., /dev/ttyUSB0, /dev/cu.usbserial-XXXX, COM3): ");
  if (scanf("%127s", rotor_port) != 1) return 1;

  printf("Enter output CSV filename (e.g., rfi_scan.csv): ");
  if (scanf("%255s", csv_filename) != 1) return 1;

  printf("Enter starting antenna direction (degrees, 0-359): ");
  if (scanf("%d", &start_deg) != 1) return 1;

  printf("Enter step length (degrees): ");
  if (scanf("%d", &step_deg) != 1) return 1;

  printf("Enter ending antenna direction (degrees, 0-359): ");
  if (scanf("%d", &end_deg) != 1) return 1;

  printf("Enter number of S-meter samples per heading: ");
  if (scanf("%d", &num_samples) != 1) return 1;

  if (start_deg < 0 || start_deg > 359 || end_deg < 0 || end_deg > 359) {
    fprintf(stderr, "Invalid headings. Start and end directions must be between 0 and 359.\n");
    return 1;
  }

  if (step_deg <= 0 || num_samples <= 0) {
    fprintf(stderr, "Invalid scan parameters. Ensure step > 0 and samples > 0.\n");
    return 1;
  }

  /* 2. Connect to K4 over TCP/IP and RT-21 over Serial */
  if (net_init() != 0) return 1;

  k4_sock = open_tcp_socket(k4_ip, k4_tcp_port);
  if (k4_sock == BAD_SOCKET) {
    net_cleanup();
    return 1;
  }

  rotor = open_serial(rotor_port, 4800);
  if (rotor == NULL) {
    close_socket(k4_sock);
    net_cleanup();
    return 1;
  }

  /* Enable K4 extended meta-mode (K41;) and disable unsolicited auto-info spam (AI0;) */
  send(k4_sock, "K41;AI0;", 8, MSG_NOSIGNAL);
  sleep_us(150000);

  /* Handle clockwise wrap-around across North (e.g., 315 to 45 becomes 315 to 405) */
  if (end_deg < start_deg) {
    end_deg += 360;
  }

  max_steps = ((end_deg - start_deg) / step_deg) + 2;
  headings = malloc(max_steps * sizeof(int));
  avg_signals = malloc(max_steps * sizeof(double));
  max_signals = malloc(max_steps * sizeof(double));

  if (headings == NULL || avg_signals == NULL || max_signals == NULL) {
    fprintf(stderr, "Memory allocation failed.\n");
    free(headings);
    free(avg_signals);
    free(max_signals);
    close_socket(k4_sock);
    close_serial(rotor);
    net_cleanup();
    return 1;
  }

  printf("\nStarting RFI Sweep...\n");

  /* 3. Sweep Loop */
  for (deg = start_deg; deg <= end_deg; deg += step_deg) {
    norm_deg = deg % 360;
    printf("Turning to %03d deg... ", norm_deg);
    fflush(stdout);

    move_rotor_and_wait(rotor, norm_deg);

    sum_dbm = 0.0;
    peak_dbm = -999.0;
    valid_samples = 0;

    for (s = 0; s < num_samples; s++) {
      if (get_k4_dbm(k4_sock, &val)) {
        sum_dbm += val;
        if (valid_samples == 0 || val > peak_dbm) {
          peak_dbm = val;
        }
        valid_samples++;
      }
      sleep_us(SAMPLE_DELAY); /* delay between samples */
    }

    headings[count] = norm_deg;
    if (valid_samples > 0) {
      avg_signals[count] = sum_dbm / valid_samples;
      max_signals[count] = peak_dbm;
      printf("Avg: %7.2f dBm | Max: %7.2f dBm\n", avg_signals[count], max_signals[count]);
    } else {
      avg_signals[count] = -999.0;
      max_signals[count] = -999.0;
      printf("Read Error\n");
    }
    count++;
  }

  /* 4. Output Terminal Table & Write CSV File */
  csv = fopen(csv_filename, "w");
  if (csv == NULL)
    perror("Warning: Could not open CSV file for writing");
  else
    fprintf(csv, "Direction_Deg,Avg_Signal_dBm,Max_Signal_dBm\n");

  /* Plain ASCII only: the Windows console often mangles the degree sign */
  printf("\n=============================================================\n");
  printf("                    RFI DIRECTIONAL SCAN                     \n");
  printf("=============================================================\n");
  printf("  Direction (Deg)  |  Avg Signal (dBm)  |  Max Signal (dBm)  \n");
  printf("-------------------+--------------------+--------------------\n");

  for (i = 0; i < count; i++) {
    if (avg_signals[i] > -900.0) {
      printf("       %03d         |     %8.2f       |     %8.2f       \n",
             headings[i], avg_signals[i], max_signals[i]);
      if (csv != NULL) {
        fprintf(csv, "%d,%.2f,%.2f\n", headings[i], avg_signals[i], max_signals[i]);
      }
    } else {
      printf("       %03d         |       ERROR        |       ERROR        \n", headings[i]);
      if (csv != NULL) {
        fprintf(csv, "%d,ERROR,ERROR\n", headings[i]);
      }
    }
  }
  printf("=============================================================\n");
  if (csv != NULL) {
    fclose(csv);
    printf("Saved CSV data to: %s\n", csv_filename);
  }

  /* Cleanup */
  free(headings);
  free(avg_signals);
  free(max_signals);
  close_socket(k4_sock);
  close_serial(rotor);
  net_cleanup();
  return 0;
}
