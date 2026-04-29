/*
 ============================================================================
 Name        : hev-main.c
 Author      : hev <r@hev.cc>
 Copyright   : Copyright (c) 2019 - 2023 hev
 Description : Main
 ============================================================================
 */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <limits.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <lwip/init.h>

#include <hev-task.h>
#include <hev-task-system.h>
#include <hev-socks5-misc.h>

#include "hev-utils.h"
#include "hev-config.h"
#include "hev-config-const.h"
#include "hev-logger.h"
#include "hev-socks5-logger.h"
#include "hev-socks5-tunnel.h"

#include "hev-main.h"

static int
hev_socks5_tunnel_main_inner (int tun_fd)
{
    const char *pid_file;
    const char *log_file;
    int log_level;
    int nofile;
    int res;

    log_file = hev_config_get_misc_log_file ();
    log_level = hev_config_get_misc_log_level ();

    res = hev_config_get_misc_connect_timeout ();
    hev_socks5_set_connect_timeout (res);
    res = hev_config_get_misc_tcp_read_write_timeout ();
    hev_socks5_set_tcp_timeout (res);
    res = hev_config_get_misc_udp_read_write_timeout ();
    hev_socks5_set_udp_timeout (res);

    res = hev_config_get_misc_udp_recv_buffer_size ();
    hev_socks5_set_udp_recv_buffer_size (res);

    res = hev_logger_init (log_level, log_file);
    if (res < 0)
        return -2;

    res = hev_socks5_logger_init (log_level, log_file);
    if (res < 0)
        return -3;

    nofile = hev_config_get_misc_limit_nofile ();
    res = set_limit_nofile (nofile);
    if (res < 0)
        LOG_I ("set limit nofile");

    pid_file = hev_config_get_misc_pid_file ();
    if (pid_file)
        run_as_daemon (pid_file);

    res = hev_task_system_init ();
    if (res < 0)
        return -4;

    lwip_init ();

    res = hev_socks5_tunnel_init (tun_fd);
    if (res < 0)
        return -5;

    hev_socks5_tunnel_run ();

    hev_socks5_tunnel_fini ();
    hev_socks5_logger_fini ();
    hev_logger_fini ();
    hev_config_fini ();
    hev_task_system_fini ();

    return 0;
}

int
hev_socks5_tunnel_main_from_file (const char *config_path, int tun_fd)
{
    int res = hev_config_init_from_file (config_path);
    if (res < 0)
        return -1;

    return hev_socks5_tunnel_main_inner (tun_fd);
}

int
hev_socks5_tunnel_main_from_str (const unsigned char *config_str,
                                 unsigned int config_len, int tun_fd)
{
    int res = hev_config_init_from_str (config_str, config_len);
    if (res < 0)
        return -1;

    return hev_socks5_tunnel_main_inner (tun_fd);
}

int
hev_socks5_tunnel_main (const char *config_path, int tun_fd)
{
    return hev_socks5_tunnel_main_from_file (config_path, tun_fd);
}

void
hev_socks5_tunnel_quit (void)
{
    hev_socks5_tunnel_stop ();
}

#ifndef ENABLE_LIBRARY
static void
show_help (const char *self_path)
{
    printf ("%s CONFIG_PATH\n", self_path);
    printf ("%s --config-str CONFIG_STR --sock-path PATH\n", self_path);
    printf ("Version: %u.%u.%u %s\n", MAJOR_VERSION, MINOR_VERSION,
            MICRO_VERSION, COMMIT_ID);
}

static void
sigint_handler (int signum)
{
    hev_socks5_tunnel_stop ();
}

static int
android_receive_fd (const char *sock_path)
{
    struct sockaddr_un addr;
    struct msghdr msg;
    struct iovec iov;
    char data;
    union
    {
        struct cmsghdr hdr;
        char buf[CMSG_SPACE (sizeof (int))];
    } control;
    int server_fd;
    int client_fd;
    int tun_fd = -1;
    ssize_t len;

    server_fd = socket (AF_UNIX, SOCK_STREAM, 0);
    if (server_fd < 0) {
        fprintf (stderr, "socket %s failed: %s\n", sock_path, strerror (errno));
        return -1;
    }

    memset (&addr, 0, sizeof (addr));
    addr.sun_family = AF_UNIX;
    if (strlen (sock_path) >= sizeof (addr.sun_path)) {
        fprintf (stderr, "sock-path too long: %s\n", sock_path);
        close (server_fd);
        return -1;
    }
    strncpy (addr.sun_path, sock_path, sizeof (addr.sun_path) - 1);

    unlink (sock_path);

    if (bind (server_fd, (struct sockaddr *)&addr, sizeof (addr)) < 0) {
        fprintf (stderr, "bind %s failed: %s\n", sock_path, strerror (errno));
        close (server_fd);
        return -1;
    }

    if (listen (server_fd, 1) < 0) {
        fprintf (stderr, "listen %s failed: %s\n", sock_path, strerror (errno));
        unlink (sock_path);
        close (server_fd);
        return -1;
    }

    client_fd = accept (server_fd, NULL, NULL);
    if (client_fd < 0) {
        fprintf (stderr, "accept %s failed: %s\n", sock_path, strerror (errno));
        unlink (sock_path);
        close (server_fd);
        return -1;
    }

    memset (&msg, 0, sizeof (msg));
    memset (&control, 0, sizeof (control));
    data = 0;
    iov.iov_base = &data;
    iov.iov_len = sizeof (data);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen = sizeof (control.buf);

    len = recvmsg (client_fd, &msg, 0);
    if (len <= 0) {
        fprintf (stderr, "recvmsg %s failed: %s\n", sock_path,
                 len < 0 ? strerror (errno) : "empty message");
        goto exit;
    }

    {
        struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg);
        if (!cmsg || cmsg->cmsg_level != SOL_SOCKET ||
            cmsg->cmsg_type != SCM_RIGHTS) {
            fprintf (stderr, "no fd received on %s\n", sock_path);
            goto exit;
        }
        memcpy (&tun_fd, CMSG_DATA (cmsg), sizeof (tun_fd));
    }

exit:
    close (client_fd);
    close (server_fd);
    unlink (sock_path);
    return tun_fd;
}

int
main (int argc, char *argv[])
{
    const char *config_path = NULL;
    const char *config_str = NULL;
    const char *sock_path = NULL;
    int i;

    if (argc < 2 || strcmp (argv[1], "--version") == 0) {
        show_help (argv[0]);
        return -1;
    }

    signal (SIGINT, sigint_handler);

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp (arg, "--config-str") == 0 && i + 1 < argc)
            config_str = argv[++i];
        else if (strcmp (arg, "--sock-path") == 0 && i + 1 < argc)
            sock_path = argv[++i];
    }

    if (config_str && sock_path) {
        int tun_fd = android_receive_fd (sock_path);
        if (tun_fd < 0)
            return -2;

        int res = hev_socks5_tunnel_main_from_str (
            (const unsigned char *)config_str,
            (unsigned int)strlen (config_str), tun_fd);
        if (res < 0)
            return -2;
        return 0;
    }

    config_path = argv[1];
    int res = hev_socks5_tunnel_main (config_path, -1);
    if (res < 0)
        return -2;

    return 0;
}
#endif /* ENABLE_LIBRARY */
