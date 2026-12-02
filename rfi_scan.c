#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <ctype.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/time.h>

#define ROTOR_DELAY 5000000 /* Wait time for rotor to settle down in microsec (5 sec; in microsec) */
#define RADIO_DELAY 500000  /* Wait time between sample reads from the radio (0.5 sec; in microsec) */
#define RADIO_TIMEOUT 120   /* in units of RADIO_DELAY cycles */
#define SAMPLE_DELAY 100000 /* Delay between taking samples (100 ms; in microseconds) */

/* Connect to Elecraft K4 via TCP/IP (default port is 9200) */
int open_tcp_socket(const char *host, int port) {

  int sock;
  struct timeval tv;
  struct sockaddr_in server_addr;
  struct hostent *he;
  
  sock = socket(AF_INET, SOCK_STREAM, 0);
  if (sock < 0) {
    perror("Error creating TCP socket");
    return -1;
  }
  
  /* Set 2-second receive timeout so read() never hangs indefinitely */
  tv.tv_sec = 2;
  tv.tv_usec = 0;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
  
  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_port = htons(port);
  
  if (inet_pton(AF_INET, host, &server_addr.sin_addr) <= 0) {
    he = gethostbyname(host);
    if (he == NULL) {
      fprintf(stderr, "Error: Could not resolve K4 hostname/IP '%s'\n", host);
      close(sock);
      return -1;
    }
    memcpy(&server_addr.sin_addr, he->h_addr_list[0], he->h_length);
  }
  
  if (connect(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
    perror("Error connecting to Elecraft K4 over TCP/IP");
    close(sock);
    return -1;
  }
  
  return sock;
}

/* Open and configure Linux serial port for Green Heron RT-21 (8N1, raw mode) */
int open_serial(const char *device, speed_t baud) {

  int fd;
  struct termios tty;
  
  fd = open(device, O_RDWR | O_NOCTTY | O_SYNC);
  if (fd < 0) {
    perror("Error opening RT-21 serial port");
    return -1;
  }
  
  if (tcgetattr(fd, &tty) != 0) {
    perror("Error from tcgetattr");
    close(fd);
    return -1;
  }
  
  cfsetospeed(&tty, baud);
  cfsetispeed(&tty, baud);
  
  tty.c_cflag = (tty.c_cflag & ~CSIZE) | CS8;
  tty.c_iflag &= ~IGNBRK;
  tty.c_lflag = 0;
  tty.c_oflag = 0;
  tty.c_cc[VMIN]  = 0;
  tty.c_cc[VTIME] = 10; /* 1.0 second read timeout */
  
  tty.c_iflag &= ~(IXON | IXOFF | IXANY);
  tty.c_cflag |= (CLOCAL | CREAD);
  tty.c_cflag &= ~(PARENB | PARODD);
  tty.c_cflag &= ~CSTOPB;
  tty.c_cflag &= ~CRTSCTS;
  
  if (tcsetattr(fd, TCSANOW, &tty) != 0) {
    perror("Error from tcsetattr");
    close(fd);
    return -1;
  }
  
  return fd;
}

/* Read from file descriptor (serial or TCP socket) until ';' delimiter or timeout */
int read_until(int fd, char *buf, int max_len, char delim) {

  int idx;
  int n;
  char c;
  
  idx = 0;
  while (idx < max_len - 1) {
    n = read(fd, &c, 1);
    if (n > 0) {
      buf[idx++] = c;
      if (c == delim) break;
    } else break;
  }
  buf[idx] = '\0';
  return idx;
}

/* Command Green Heron RT-21 to turn and wait until it arrives */
void move_rotor_and_wait(int rotor_fd, int target_deg) {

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
  tcflush(rotor_fd, TCIOFLUSH);
  if (write(rotor_fd, cmd, strlen(cmd)) < 0) {
    perror("Error writing to RT-21");
    return;
  }
  
  timeout_cycles = RADIO_TIMEOUT; /* ~60 seconds max wait */
  while (timeout_cycles-- > 0) {
    usleep(RADIO_DELAY); /* delay between polls */
    tcflush(rotor_fd, TCIFLUSH);
    if (write(rotor_fd, "AI1;", 4) < 0) {
      perror("Error polling RT-21");
      return;
    }
    
    len = read_until(rotor_fd, resp, sizeof(resp), ';');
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
	  usleep(ROTOR_DELAY); /* Brief rotor settle time */
	  return;
	}
      }
    }
  }
  printf("Warning: Rotor timed out reaching %d deg.\n", target_deg);
}

/* Query Elecraft K4 high-res S-meter (SMH;) in dBm over TCP */
int get_k4_dbm(int k4_sock, double *dbm_out) {

  char resp[128];
  char discard[256];
  char *p;
  int attempts;
  int len;
  
  /* Drain any unsolicited traffic sitting in the TCP buffer */
  while (recv(k4_sock, discard, sizeof(discard), MSG_DONTWAIT) > 0); /* Discard stale bytes */
  
  if (send(k4_sock, "SMH;", 4, 0) < 0) return 0;
  
  for (attempts = 0; attempts < 5; attempts++) {
    len = read_until(k4_sock, resp, sizeof(resp), ';');
    if (len <= 0) break;
    p = strstr(resp, "SMH");
    if (p != NULL && strlen(p) >= 7) {
      *dbm_out = atof(p + 3);
      return 1;
    }
  }
  return 0;
}

int main(void) {

  char k4_ip[128];
  char rotor_port[128];
  char csv_filename[256];
  int k4_tcp_port;
  int start_deg;
  int step_deg;
  int end_deg;
  int num_samples;
  int k4_sock;
  int rotor_fd;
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

  printf("Enter Green Heron RT-21 serial port (e.g., /dev/ttyUSB0): ");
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
  k4_sock = open_tcp_socket(k4_ip, k4_tcp_port);
  if (k4_sock < 0) return 1;

  rotor_fd = open_serial(rotor_port, B4800);
  if (rotor_fd < 0) {
    close(k4_sock);
    return 1;
  }

  /* Enable K4 extended meta-mode (K41;) and disable unsolicited auto-info spam (AI0;) */
  send(k4_sock, "K41;AI0;", 8, 0);
  usleep(150000);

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
    close(k4_sock);
    close(rotor_fd);
    return 1;
  }
  
  printf("\nStarting RFI Sweep...\n");
  
  /* 3. Sweep Loop */
  for (deg = start_deg; deg <= end_deg; deg += step_deg) {
    norm_deg = deg % 360;
    printf("Turning to %03d deg... ", norm_deg);
    fflush(stdout);
    
    move_rotor_and_wait(rotor_fd, norm_deg);
    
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
      usleep(SAMPLE_DELAY); /* delay between samples */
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
  
  printf("\n=============================================================\n");
  printf("                    RFI DIRECTIONAL SCAN                     \n");
  printf("=============================================================\n");
  printf("  Direction (Deg)  |  Avg Signal (dBm)  |  Max Signal (dBm)  \n");
  printf("-------------------+--------------------+--------------------\n");
  
  for (i = 0; i < count; i++) {
    if (avg_signals[i] > -900.0) {
      printf("       %03d°        |     %8.2f       |     %8.2f       \n",
	     headings[i], avg_signals[i], max_signals[i]);
      if (csv != NULL) {
	fprintf(csv, "%d,%.2f,%.2f\n", headings[i], avg_signals[i], max_signals[i]);
      }
    } else {
      printf("       %03d°        |       ERROR        |       ERROR        \n", headings[i]);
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
  close(k4_sock);
  close(rotor_fd);
 return 0;
}
