/* Copyright (C) 2025 John Törnblom
   Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.  */

#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cmd.h"
#include "io.h"
#include "log.h"
#include "notify.h"

#define FTP_LINE_MAX (PATH_MAX + 256)

typedef struct ftp_command {
  const char *name;
  ftp_command_fn_t *func;
} ftp_command_t;

static ftp_command_t commands[] = {
  { "ABOR", ftp_cmd_ABOR },        { "APPE", ftp_cmd_APPE },
  { "CDUP", ftp_cmd_CDUP },        { "CWD", ftp_cmd_CWD },
  { "DELE", ftp_cmd_DELE },        { "EPRT", ftp_cmd_EPRT },
  { "EPSV", ftp_cmd_EPSV },        { "FEAT", ftp_cmd_FEAT },
  { "LIST", ftp_cmd_LIST },        { "MDTM", ftp_cmd_MDTM },
  { "MFF", ftp_cmd_MFF },          { "MFMT", ftp_cmd_MFMT },
  { "MKD", ftp_cmd_MKD },          { "MLSD", ftp_cmd_MLSD },
  { "MLST", ftp_cmd_MLST },        { "NLST", ftp_cmd_NLST },
  { "NOOP", ftp_cmd_NOOP },        { "OPTS", ftp_cmd_OPTS },
  { "PASS", ftp_cmd_PASS },        { "PASV", ftp_cmd_PASV },
  { "PORT", ftp_cmd_PORT },        { "PWD", ftp_cmd_PWD },
  { "QUIT", ftp_cmd_QUIT },        { "REST", ftp_cmd_REST },
  { "RETR", ftp_cmd_RETR },        { "RMD", ftp_cmd_RMD },
  { "RNFR", ftp_cmd_RNFR },        { "RNTO", ftp_cmd_RNTO },
  { "SIZE", ftp_cmd_SIZE },        { "STOR", ftp_cmd_STOR },
  { "SYST", ftp_cmd_SYST },        { "TYPE", ftp_cmd_TYPE },
  { "USER", ftp_cmd_USER },

  { "KILL", ftp_cmd_KILL },        { "MTRW", ftp_cmd_MTRW },
  { "SELF", ftp_cmd_SELF },        { "CHMOD", ftp_cmd_CHMOD },

  { "XCUP", ftp_cmd_CDUP },        { "XCWD", ftp_cmd_CWD },
  { "XMKD", ftp_cmd_MKD },         { "XPWD", ftp_cmd_PWD },
  { "XRMD", ftp_cmd_RMD },

  { "XRCP", ftp_cmd_unavailable }, { "XRSQ", ftp_cmd_unavailable },
  { "XSEM", ftp_cmd_unavailable }, { "XSEN", ftp_cmd_unavailable },
};

static int nb_ftp_commands = (sizeof(commands) / sizeof(ftp_command_t));

/* Read one command line byte by byte (no buffering, so later data stays on
 * the socket). Drops CR, truncates overflow but keeps consuming until LF,
 * and returns 1 for an overlong line, -1 on EOF/error. */
static int
ftp_readline(int fd, char *buf, size_t size) {
  size_t position = 0;
  int overflow = 0;
  char c;
  int len;

  while(1) {
    len = read(fd, &c, 1);
    if(len == -1 && errno == EINTR) {
      continue;
    }

    if(len <= 0) {
      return -1;
    }

    if(c == '\r') {
      continue;
    }

    if(c == '\n') {
      buf[position] = '\0';
      return overflow;
    }

    if(position + 1 < size) {
      buf[position++] = c;
    } else {
      overflow = 1;
    }
  }
}

/* Strip leading telnet IAC sequences some clients send before a command.
 * WILL/WONT/DO/DONT (251-254) carry an option byte, others are 2 bytes. */
static char *
ftp_skip_telnet(char *line) {
  while((uint8_t)line[0] == 0xFF && line[1]) {
    if((uint8_t)line[1] >= 251 && (uint8_t)line[1] <= 254 && line[2]) {
      line += 3;
    } else {
      line += 2;
    }
  }

  return line;
}

static int
ftp_execute(ftp_env_t *env, char *line) {
  char *sep = strchr(line, ' ');
  char *arg = strchr(line, 0);

  if(sep) {
    sep[0] = 0;
    arg = sep + 1;
  }

  for(int i = 0; i < nb_ftp_commands; i++) {
    if(strcasecmp(line, commands[i].name)) {
      continue;
    }

    return commands[i].func(env, arg);
  }

  return ftp_cmd_unknown(env, arg);
}

static int
ftp_greet(ftp_env_t *env) {
  char msg[0x200];
  size_t len;

  snprintf(msg, sizeof(msg),
           "220-Welcome to ftpsrv.elf running on pid %d\r\n"
           "220-Version: %s (built %s %s)\r\n"
           "220 Service is ready\r\n",
           getpid(), VERSION_TAG, __DATE__, __TIME__);

  len = strlen(msg);
  if(io_nwrite(env->active_fd, msg, len)) {
    return -1;
  }

  return 0;
}

static void *
ftp_thread(void *args) {
  ftp_env_t env;
  bool running;
  char *cmd;
  int status;
  int opt;

  env.data_fd = -1;
  env.passive_fd = -1;
  env.active_fd = (int)(long)args;

  env.type = 'I';
  env.data_offset = 0;
  env.self2elf = 0;
  env.readbuf = NULL;
  env.linebuf = NULL;
  env.mlst_facts = FTP_FACT_ALL;
  env.epsv_all = 0;

  strcpy(env.cwd, "/");
  memset(env.rename_path, 0, sizeof(env.rename_path));
  memset(&env.data_addr, 0, sizeof(env.data_addr));

  opt = 1;
  if(setsockopt(env.active_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt))) {
    LOG_PERROR("setsockopt");
  }

  env.readbuf_size = IO_COPY_BUFSIZE;
  env.readbuf = mem_alloc(env.readbuf_size);
  env.linebuf = mem_alloc(FTP_LINE_MAX);
  if(!env.readbuf || !env.linebuf) {
    LOG_PERROR("mmap");
    running = 0;
  } else {
    running = !ftp_greet(&env);
  }

  while(running) {
    if((status = ftp_readline(env.active_fd, env.linebuf, FTP_LINE_MAX)) < 0) {
      break;
    }

    if(status > 0) {
      if(ftp_active_printf(&env, "500 Line too long\r\n")) {
        break;
      }
      continue;
    }

    cmd = ftp_skip_telnet(env.linebuf);
    if(!strncasecmp(cmd, "SITE ", 5)) {
      cmd += 5;
    }

    if(ftp_execute(&env, cmd)) {
      running = false;
    }
  }

  if(env.active_fd > 0) {
    close(env.active_fd);
  }

  if(env.passive_fd > 0) {
    close(env.passive_fd);
  }

  if(env.data_fd > 0) {
    close(env.data_fd);
  }

  mem_free(env.readbuf);
  mem_free(env.linebuf);

  pthread_exit(NULL);

  return NULL;
}

/* Detect a suspend/resume cycle: CLOCK_MONOTONIC stops while suspended
 * but wall time does not, so a jump in their difference marks a resume
 * after which the listening socket must be recreated. */
static int
resumed_from_suspend(void) {
  static time_t last_offset;
  static int known;
  struct timespec mono;
  time_t offset;
  int resumed;

  if(clock_gettime(CLOCK_MONOTONIC, &mono)) {
    return 0;
  }
  offset = time(0) - mono.tv_sec;
  resumed = known && offset - last_offset > 5;
  last_offset = offset;
  known = 1;

  return resumed;
}

int
ftp_serve(uint16_t port, int notify_user) {
  struct sockaddr_in server_addr;
  struct sockaddr_in client_addr;
  char ip[INET_ADDRSTRLEN];
  struct ifaddrs *ifaddr;
  int ifaddr_wait = 1;
  socklen_t addr_len;
  pthread_t trd;
  int connfd;
  int srvfd;

  puts(".-------------------------------------------------------------.");
  puts("|  __   _                                             _    __ |");
  puts("| / _| | |_   _ __    ___   _ __  __   __       ___  | |  / _||");
  puts("|| |_  | __| | '_ \\  / __| | '__| \\ \\ / /      / _ \\ | | | |_ |");
  puts("||  _| | |_  | |_) | \\__ \\ | |     \\ V /   _  |  __/ | | |  _||");
  puts("||_|    \\__| | .__/  |___/ |_|      \\_/   (_)  \\___| |_| |_|  |");
  puts("|            |_|                                              |");
  printf("| %-13s  https://github.com/ps-payload-dev/ftpsrv-nxg |\n",
         VERSION_TAG);
  puts("'-------------------------------------------------------------'");
  puts("");
  printf("Compiled at %s %s, running on port %d\n", __DATE__, __TIME__, port);

  if(getifaddrs(&ifaddr) == -1) {
    LOG_PERROR("getifaddrs");
    return -1;
  }

  for(struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
    if(ifa->ifa_addr == NULL) {
      continue;
    }

    if(ifa->ifa_addr->sa_family != AF_INET) {
      continue;
    }

    if(!strncmp("lo", ifa->ifa_name, 2)) {
      continue;
    }

    struct sockaddr_in *in = (struct sockaddr_in *)ifa->ifa_addr;
    inet_ntop(AF_INET, &(in->sin_addr), ip, sizeof(ip));

    if(!strncmp("0.", ip, 2)) {
      continue;
    }

    if(notify_user) {
      notify("Serving FTP on %s:%d (%s)", ip, port, ifa->ifa_name);
    }

    ifaddr_wait = 0;
  }

  freeifaddrs(ifaddr);

  if(ifaddr_wait) {
    return 0;
  }

  if((srvfd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    LOG_PERROR("socket");
    return -1;
  }

  if(setsockopt(srvfd, SOL_SOCKET, SO_REUSEADDR, &(int){ 1 }, sizeof(int))
     < 0) {
    LOG_PERROR("setsockopt");
    close(srvfd);
    return -1;
  }

  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  server_addr.sin_port = htons(port);

  if(bind(srvfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) != 0) {
    LOG_PERROR("bind");
    close(srvfd);
    return -1;
  }

  if(listen(srvfd, SOMAXCONN) != 0) {
    LOG_PERROR("listen");
    close(srvfd);
    return -1;
  }

  fcntl(srvfd, F_SETFL, fcntl(srvfd, F_GETFL, 0) | O_NONBLOCK);

  int stale = 0;

  while(1) {
    struct pollfd pfd = { .fd = srvfd, .events = POLLIN };
    int ready = poll(&pfd, 1, 1000);

    if(!ready) {
      stale = 0;
    }
    if(resumed_from_suspend()) {
      LOG_PUTS("the system resumed, opening a new listener");
      break;
    }
    if(ready > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      LOG_PUTS("the listener was lost, opening a new one");
      break;
    }

    addr_len = sizeof(client_addr);
    if((connfd = accept(srvfd, (struct sockaddr *)&client_addr, &addr_len))
       < 0) {
      if(errno == EINTR || errno == ECONNABORTED || errno == EAGAIN
         || errno == EWOULDBLOCK) {
        if(ready != 0 && ++stale >= 5) {
          LOG_PUTS("the listener went stale, opening a new one");
          break;
        }
        continue;
      }
      LOG_PERROR("accept");
      break;
    }
    stale = 0;
    fcntl(connfd, F_SETFL, fcntl(connfd, F_GETFL, 0) & ~O_NONBLOCK);

    if(!pthread_create(&trd, NULL, ftp_thread, (void *)(long)connfd)) {
      pthread_detach(trd);
    } else {
      close(connfd);
    }
  }

  return close(srvfd);
}
