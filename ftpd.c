/*
 * Copyright (c) 2002 Florian Schulze.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the authors nor the names of the contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * ftpd.c - This file is part of the FTP daemon for lwIP
 *
 */

/*
 * 2021-12-28: Modified by Terje Io for grblHAL networking
 * 2025-03-06: Modified by Terje Io for grblHAL VFS
 * 2026-01-16: Modified by Terje Io to use absolute paths vs VFS
 * 2026-11-13: Added FTPS, implicit mode 
 */

/*
 * Based on this version: https://github.com/toelke/lwip-ftpd
 */

#include "driver.h"

#if FTP_ENABLE && FS_ENABLE

#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include <string.h>
#include <time.h>

#include "ftpd.h"
#include "sfifo.h"
#include "networking.h"

#include "grbl/vfs.h"
#include "grbl/stream_file.h"
#include "grbl/strutils.h"
#include "grbl/platform.h"

#if FS_ENABLE & FS_SDCARD
#include "sdcard/sdcard.h"
#endif

#ifndef FTPD_POLL_INTERVAL
#define FTPD_POLL_INTERVAL 4
#endif

#ifdef LWIP_DEBUGF
#undef LWIP_DEBUGF
#endif

#define FTPD_DEBUG 0

#if FTPD_DEBUG

#define LWIP_DEBUGF(debug, message) do { dbg message; } while(0)

void dbg (char *msg, ...)
{
    char buffer[200];
    va_list arg;
    va_start(arg, msg);
    vsprintf(buffer, msg, arg);
    va_end(arg);
    hal.stream.write(buffer);
}

#else
#define LWIP_DEBUGF(debug, message)
#endif

#define TELNET_IAC 255

#ifndef FTP_TXPOLL
#define FTP_TXPOLL 0
#endif

#ifndef EINVAL
#define EINVAL 1
#define ENOMEM 2
#define ENODEV 3
#endif

//PROGMEM static char const msg110[] = "110 MARK %s = %s.";
/*
         110 Restart marker reply.
             In this case, the text is exact and not left to the
             particular implementation; it must read:
                  MARK yyyy = mmmm
             Where yyyy is User-process data stream marker, and mmmm
             server's equivalent marker (note the spaces between markers
             and "=").
*/
PROGMEM static char const msg120[] = "120 Service ready in nnn minutes.";
//PROGMEM static char const msg125[] = "125 Data connection already open; transfer starting.";
PROGMEM static char const msg150[] = "150 File status okay; about to open data connection.";
PROGMEM static char const msg150recv[] = "150 Opening BINARY mode data connection for %s (%i bytes).";
PROGMEM static char const msg150stor[] = "150 Opening BINARY mode data connection for %s.";
PROGMEM static char const msg200[] = "200 Command okay.";
//PROGMEM static char const msg202[] = "202 Command not implemented, superfluous at this site.";
//PROGMEM static char const msg211[] = "211 System status, or system help reply.";
//PROGMEM static char const msg212[] = "212 Directory status.";
//PROGMEM static char const msg213[] = "213 File status.";
//PROGMEM static char const msg214[] = "214 %s.";
/*
             214 Help message.
             On how to use the server or the meaning of a particular
             non-standard command.  This reply is useful only to the
             human user.
*/
PROGMEM static char const msg214SYST[] = "214 %s system type.";
/*
         215 NAME system type.
             Where NAME is an official system name from the list in the
             Assigned Numbers document.
*/
PROGMEM static char const msg220[] = "220 lwIP FTP Server ready.";
/*
         220 Service ready for new user.
*/
PROGMEM static char const msg221[] = "221 Goodbye.";
/*
         221 Service closing control connection.
             Logged out if appropriate.
*/
//PROGMEM static char const msg225[] = "225 Data connection open; no transfer in progress.";
PROGMEM static char const msg226[] = "226 Closing data connection.";
/*
             Requested file action successful (for example, file
             transfer or file abort).
*/
PROGMEM static char const msg227[] = "227 Entering Passive Mode (%i,%i,%i,%i,%i,%i).";
/*
         227 Entering Passive Mode (h1,h2,h3,h4,p1,p2).
*/
PROGMEM static char const msg230[] = "230 User logged in, proceed.";
PROGMEM static char const msg250[] = "250 Requested file action okay, completed.";
PROGMEM static char const msg257PWD[] = "257 \"%s\" is current directory.";
PROGMEM static char const msg257[] = "257 \"%s\" created.";
/*
         257 "PATHNAME" created.
*/
PROGMEM static char const msg331[] = "331 User name okay, need password.";
//PROGMEM static char const msg332[] = "332 Need account for login.";
PROGMEM static char const msg350[] = "350 Requested file action pending further information.";
//PROGMEM static char const msg421[] = "421 Service not available, closing control connection.";
/*
             This may be a reply to any command if the service knows it
             must shut down.
*/
PROGMEM static char const msg425[] = "425 Can't open data connection.";
//PROGMEM static char const msg426[] = "426 Connection closed; transfer aborted.";
PROGMEM static char const msg450[] = "450 Requested file action not taken.";
/*
             File unavailable (e.g., file busy).
*/
PROGMEM static char const msg451[] = "451 Requested action aborted: local error in processing.";
PROGMEM static char const msg452[] = "452 Requested action not taken.";
/*
             Insufficient storage space in system.
*/
//PROGMEM static char const msg500[] = "500 Syntax error, command unrecognized.";
/*
             This may include errors such as command line too long.
*/
PROGMEM static char const msg501[] = "501 Syntax error in parameters or arguments.";
PROGMEM static char const msg502[] = "502 Command not implemented.";
PROGMEM static char const msg503[] = "503 Bad sequence of commands.";
//PROGMEM static char const msg504[] = "504 Command not implemented for that parameter.";
//PROGMEM static char const msg530[] = "530 Not logged in.";
//PROGMEM static char const msg532[] = "532 Need account for storing files.";
PROGMEM static char const msg550[] = "550 Requested action not taken.";
/*
             File unavailable (e.g., file not found, no access).
*/
//PROGMEM static char const msg551[] = "551 Requested action aborted: page type unknown.";
//PROGMEM static char const msg552[] = "552 Requested file action aborted.";
/*
             Exceeded storage allocation (for current directory or
             dataset).
*/
//PROGMEM static char const msg553[] = "553 Requested action not taken.";
/*
             File name not allowed.
*/

enum ftpd_state_e {
    FTPD_USER,
    FTPD_PASS,
    FTPD_IDLE,
    FTPD_NLST,
    FTPD_LIST,
    FTPD_RETR,
    FTPD_RNFR,
    FTPD_STOR,
    FTPD_QUIT
};

static const char *month_table[] = {
    "Jan",
    "Feb",
    "Mar",
    "Apr",
    "May",
    "Jun",
    "Jul",
    "Aug",
    "Sep",
    "Oct",
    "Nov",
    "Dec"
};

typedef struct {
    int connected;
    int eof;
    vfs_dir_t *vfs_dir;
    vfs_dirent_t *vfs_dirent;
    vfs_file_t *vfs_file;
    sfifo_t fifo;
    struct altcp_pcb *msgpcb;
    struct ftpd_msgstate *msgfs;
} ftpd_datastate_t;

typedef struct  {
    char *text;
    int len;
} ftpd_cmd_t;

typedef struct ftpd_msgstate {
    bool welcome;
    bool encrypt;
    bool passive;
    enum ftpd_state_e state;
    sfifo_t fifo;
    vfs_t *vfs;
    struct ip4_addr dataip;
    u16_t dataport;
    struct altcp_pcb *datalistenpcb;
    struct altcp_pcb *datapcb;
    ftpd_datastate_t *datafs;
    char *renamefrom;
    ftpd_cmd_t cmd;
    char _cwd[101];
    string_t cwdb;
    string_t cwd;
} ftpd_msgstate_t;

#if FTP_TXPOLL
static struct {
    ftpd_datastate_t *fsd;
    struct altcp_pcb *pcb;
} poll;
#endif

static bool fs_mounted = false;
static on_vfs_mount_ptr on_vfs_mount;
static on_vfs_unmount_ptr on_vfs_unmount;
#if FTP_ENABLE_FTPS
static struct altcp_tls_config *tls_config;
#endif

static void send_msg (struct altcp_pcb *pcb, ftpd_msgstate_t *fsm, const char *msg, ...);

FLASHMEM static void ftpd_dataerr (void *arg, err_t err)
{
    ftpd_datastate_t *fsd = arg;

    LWIP_DEBUGF(FTPD_DEBUG, ("ftpd_dataerr: %s (%i)\n", lwip_strerr(err), err));
    if(fsd) {
        fsd->msgfs->datafs = NULL;
        fsd->msgfs->state = FTPD_IDLE;
        free(fsd);
    }
}

FLASHMEM static char *get_path (char *name, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path = NULL;

    if(!(name == NULL || *name == '\0')) {
        if(*name == '/') {
            path = name;
        } else if((path = malloc(strlen(fsm->cwd.name) + strlen(name) + 2))) {
            strcpy(path, fsm->cwd.name);
            if(fsm->cwd.name[1] != '\0')
                strcat(path, "/");
            strcat(path, name);
        } else {
            LWIP_DEBUGF(FTPD_DEBUG, ("get_path: Out of memory\n"));
            send_msg(pcb, fsm, msg451);
        }
    } else
        send_msg(pcb, fsm, msg501);

    return path;
}

FLASHMEM static void ftpd_dataclose (struct altcp_pcb *pcb, ftpd_datastate_t *fsd)
{
    if(fsd->vfs_file)
        vfs_close(fsd->vfs_file);

    if(fsd->vfs_dir)
        vfs_closedir(fsd->vfs_dir);

    altcp_arg(pcb, NULL);
    altcp_sent(pcb, NULL);
    altcp_recv(pcb, NULL);
    altcp_close(pcb);

    if(fsd->msgfs) {
        if(fsd->msgfs->datalistenpcb) {
            altcp_arg(fsd->msgfs->datalistenpcb, NULL);
            altcp_accept(fsd->msgfs->datalistenpcb, NULL);
            altcp_close(fsd->msgfs->datalistenpcb);
            fsd->msgfs->datalistenpcb = NULL;
        }
        fsd->msgfs->datafs = NULL;
        fsd->msgfs->state = FTPD_IDLE;
    }

    sfifo_close(&fsd->fifo);
    free(fsd);
}

FLASHMEM static void send_data (struct altcp_pcb *pcb, ftpd_datastate_t *fsd)
{
    u16_t len;

    if((len = sfifo_used(&fsd->fifo)) > 0) {

        int i = fsd->fifo.readpos;

        /* We cannot send more data than space available in the send buffer. */
        len = altcp_sndbuf(pcb) < len ? altcp_sndbuf(pcb) : len;

        LWIP_DEBUGF(FTPD_DEBUG, ("send_data: %d %d %d\n", len, i, *(fsd->fifo.buffer + i)));

        if((i + len) > fsd->fifo.size) {
            if(altcp_write(pcb, fsd->fifo.buffer + i, (u16_t)(fsd->fifo.size - i), 1) != ERR_OK) {
                LWIP_DEBUGF(FTPD_DEBUG, ("send_data: error writing!\n"));
                return;
            }
            len -= fsd->fifo.size - i;
            fsd->fifo.readpos = 0;
            i = 0;
        }

        if(altcp_write(pcb, fsd->fifo.buffer + i, len, 1) != ERR_OK) {
            LWIP_DEBUGF(FTPD_DEBUG, ("send_data: error writing!\n"));
        } else {
            fsd->fifo.readpos += len;
            if(fsd->eof && sfifo_used(&fsd->fifo) == 0)
                altcp_output(pcb);
        }
    }
}

FLASHMEM static void send_file (ftpd_datastate_t *fsd, struct altcp_pcb *pcb)
{
    static char buffer[512];

    if(!fsd->connected)
        return;

    size_t len = 0;
    vfs_errno = 0;

    if(fsd->vfs_file) {

        LWIP_DEBUGF(FTPD_DEBUG, ("send_file: %d\n", sfifo_space(&fsd->fifo)));

        while((len = sfifo_space(&fsd->fifo)) > 256) {

            len = vfs_read(buffer, 1, len > sizeof(buffer) ? sizeof(buffer) : len, fsd->vfs_file);

            if(vfs_errno) {
                fsd->vfs_file = NULL; /* FS error */
                break;
            }

            if(len > 0)
                sfifo_write(&fsd->fifo, buffer, len);

            if((fsd->eof = vfs_eof(fsd->vfs_file))) {
                vfs_close(fsd->vfs_file);
                fsd->vfs_file = NULL;
                break;
            }
        }

        if(len >= 0)
            send_data(pcb, fsd);
    }

    if(!fsd->vfs_file) {
        if(vfs_errno == 0 && sfifo_used(&fsd->fifo) > 0)
            send_data(pcb, fsd);
        else {
            ftpd_msgstate_t *fsm = fsd->msgfs;
            struct altcp_pcb *msgpcb = fsd->msgpcb;
            ftpd_dataclose(pcb, fsd);
            send_msg(msgpcb, fsm, vfs_errno ? msg451 : msg226);
        }
    }
}

FLASHMEM static void send_next_directory (ftpd_datastate_t *fsd, struct altcp_pcb *pcb, int shortlist)
{
    int len;
    char buffer[512];

    while(true) {

        if(fsd->vfs_dirent == NULL)
            fsd->vfs_dirent = fs_mounted ? vfs_readdir(fsd->vfs_dir) : NULL;

        while(fsd->vfs_dirent && fsd->vfs_dirent->st_mode.hidden)
            fsd->vfs_dirent = vfs_readdir(fsd->vfs_dir);

        if(!(fsd->eof = fsd->vfs_dirent == NULL)) {
            if(shortlist) {
                len = sprintf(buffer, "%s\r\n", fsd->vfs_dirent->name);
                if(sfifo_space(&fsd->fifo) < len) {
                    send_data(pcb, fsd);
                    return;
                }
                sfifo_write(&fsd->fifo, buffer, len);
                fsd->vfs_dirent = NULL;
            } else {
                vfs_stat_t st;
                time_t current_time = (time_t)-1;
                int current_year;
                struct tm *s_time;
#ifndef __IMXRT1062__
                time(&current_time);
#endif
                s_time = gmtime(&current_time);
                current_year = s_time->tm_year;

                if(fsd->msgfs->cwd.name[1])
                    strcat(strcat(strcpy(buffer, fsd->msgfs->cwd.name), "/"), fsd->vfs_dirent->name);
                else
                    strcat(strcpy(buffer, "/"), fsd->vfs_dirent->name);

                vfs_stat(buffer, &st);

#ifdef ESP_PLATFORM
                s_time = gmtime(&st.st_mtim);
#else
                s_time = gmtime(&st.st_mtime);
#endif
                if(s_time->tm_year == current_year)
                    len = sprintf(buffer, "-rw-rw-rw-   1 user     ftp  %11" UINT32SFMT " %s %02i %02i:%02i %s\r\n", (uint32_t)st.st_size, month_table[s_time->tm_mon], s_time->tm_mday, s_time->tm_hour, s_time->tm_min, fsd->vfs_dirent->name);
                else
                    len = sprintf(buffer, "-rw-rw-rw-   1 user     ftp  %11" UINT32SFMT " %s %02i %5i %s\r\n", (uint32_t)st.st_size, month_table[s_time->tm_mon], s_time->tm_mday, s_time->tm_year + 1900, fsd->vfs_dirent->name);

                if(st.st_mode.directory) {
                    buffer[0] = 'd';
                    if(st.st_mode.system)
                        buffer[9] = 't';
                }

                if(st.st_mode.read_only)
                    buffer[2] = buffer[5] = buffer[8] = '-';

                if(sfifo_space(&fsd->fifo) < len) {
                    send_data(pcb, fsd);
                    return;
                }
                sfifo_write(&fsd->fifo, buffer, len);
                fsd->vfs_dirent = NULL;
            }
        } else {
            if(sfifo_used(&fsd->fifo) > 0)
                send_data(pcb, fsd);
            else {
                ftpd_msgstate_t *fsm = fsd->msgfs;
                struct altcp_pcb *msgpcb = fsd->msgpcb;
                ftpd_dataclose(pcb, fsd);
                fsm->datapcb = NULL;
                send_msg(msgpcb, fsm, msg226);
            }
            break;
        }
    }
}

FLASHMEM static err_t ftpd_datasent (void *arg, struct altcp_pcb *pcb, u16_t len)
{
    ftpd_datastate_t *fsd = arg;

    switch(fsd->msgfs->state) {
        case FTPD_LIST:
            send_next_directory(fsd, pcb, 0);
            break;
        case FTPD_NLST:
            send_next_directory(fsd, pcb, 1);
            break;
        case FTPD_RETR:
#if FTP_TXPOLL
            poll.fsd = fsd;
            poll.pcb = pcb;
#else
            send_file(fsd, pcb);
#endif
            break;
        default:
            break;
    }

    return ERR_OK;
}

FLASHMEM static err_t ftpd_datarecv (void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err)
{
    ftpd_datastate_t *fsd = arg;

    if(err == ERR_OK && p) {

        u16_t tot_len = 0;

        struct pbuf *q = p;
        do {
            size_t len = vfs_write(q->payload, 1, q->len, fsd->vfs_file);
            tot_len += len;
            if(len != q->len)
                break;
        } while((q = q->next));

        /* Inform TCP that we have taken the data. */
        altcp_recved(pcb, tot_len);
        pbuf_free(p);
    }

    if(err == ERR_OK && p == NULL) {

        ftpd_msgstate_t *fsm = fsd->msgfs;
        struct altcp_pcb *msgpcb = fsd->msgpcb;

        ftpd_dataclose(pcb, fsd);
        fsm->datapcb = NULL;
        send_msg(msgpcb, fsm, msg226);
    }

    return ERR_OK;
}

FLASHMEM static err_t ftpd_datapoll (void *arg, struct altcp_pcb *pcb)
{
    ftpd_datastate_t *fsd = arg;

    if(fsd) {

        if(!fsd->connected && altcp_sndbuf(pcb)) {
            fsd->connected = 1;
            altcp_poll(pcb, NULL, 0);
        }

        if(fsd->connected)
            ftpd_datasent(fsd, pcb, 0);
    }

    return ERR_OK;
}

FLASHMEM static err_t ftpd_dataconnected (void *arg, struct altcp_pcb *pcb, err_t err)
{
    ftpd_datastate_t *fsd = arg;

    fsd->msgfs->datapcb = pcb;
    if(!(fsd->connected = !!altcp_sndbuf(pcb)))
        altcp_poll(pcb, ftpd_datapoll, 1);

#if FTP_ENABLE_FTPS
    altcp_arg(pcb, fsd); //TODO: why is this needed when TLS is enabled?
#endif

    /* Tell TCP that we wish to be informed of incoming data by a call
       to the ftpd_datarecv() function. */
    altcp_recv(pcb, ftpd_datarecv);

    /* Tell TCP that we wish be to informed of data that has been
       successfully sent by a call to the ftpd_sent() function. */
    altcp_sent(pcb, ftpd_datasent);
    altcp_err(pcb, ftpd_dataerr);

    if(fsd->connected)
        ftpd_datasent(fsd, pcb, 0);

    return ERR_OK;
}
FLASHMEM static ftpd_datastate_t *init_dataconnection (struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    ftpd_datastate_t *ds;

    if((ds = calloc(1, sizeof(ftpd_datastate_t)))) {
        if(sfifo_init(&ds->fifo, 3000)) {
            free(ds);
            ds = NULL;
            LWIP_DEBUGF(FTPD_DEBUG, ("open_dataconnection: Out of memory\n"));
            send_msg(pcb, fsm, msg451);
        } else {
            ds->msgfs = fsm;
            ds->msgpcb = pcb;
        }
    }

    return ds;
}

FLASHMEM static bool open_dataconnection (struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    if(fsm->passive)
        return false;

    /* Allocate memory for the structure that holds the state of the connection. */
    if(!(fsm->datafs = init_dataconnection(pcb, fsm)))
        return true;

#if FTP_ENABLE_FTPS
    if(tls_config)
        fsm->datapcb = altcp_tls_new(tls_config, IPADDR_TYPE_ANY);
    else
#endif
    fsm->datapcb = altcp_tcp_new_ip_type(IPADDR_TYPE_ANY);

    if(fsm->datapcb == NULL) {
        sfifo_close(&fsm->datafs->fifo);
        free(fsm->datafs);
        fsm->datafs = NULL;
        send_msg(pcb, fsm, msg451);
        return true;
    }

    /* Tell TCP that this is the structure we wish to be passed for our callbacks. */
    altcp_arg(fsm->datapcb, fsm->datafs);
    ip_addr_t dataip;
    IP_SET_TYPE_VAL(dataip, IPADDR_TYPE_V4);
    ip4_addr_copy(*ip_2_ip4(&dataip), fsm->dataip);
    altcp_connect(fsm->datapcb, &dataip, fsm->dataport, ftpd_dataconnected);
    LWIP_DEBUGF(FTPD_DEBUG, ("open con\n"));

    return false;
}

FLASHMEM static void cmd_user (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    send_msg(pcb, fsm, msg331);
    fsm->state = FTPD_PASS;
    /*
       send_msg(pcb, fs, msgLoginFailed);
       fs->state = FTPD_QUIT;
     */
}

FLASHMEM static void cmd_pass (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    send_msg(pcb, fsm, msg230);
    fsm->state = FTPD_IDLE;
    /*
       send_msg(pcb, fs, msgLoginFailed);
       fs->state = FTPD_QUIT;
     */
}

FLASHMEM static void cmd_port (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    unsigned pHi, pLo;
    unsigned ip[4];

    if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &(ip[0]), &(ip[1]), &(ip[2]), &(ip[3]), &pHi, &pLo) != 6)
        send_msg(pcb, fsm, msg501);
    else {
        IP4_ADDR(&fsm->dataip, (u8_t) ip[0], (u8_t) ip[1], (u8_t) ip[2], (u8_t) ip[3]);
        fsm->dataport = ((u16_t) pHi << 8) | (u16_t) pLo;
        send_msg(pcb, fsm, msg200);
    }
}

FLASHMEM static void cmd_quit (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    send_msg(pcb, fsm, msg221);
    fsm->state = FTPD_QUIT;
}

FLASHMEM static void cmd_cdup (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    bool was_root = !fsm->cwd.name[1];
    char *p = strrchr(fsm->cwd.name, '/');
    if(p != fsm->cwd.name)
        *p = '\0';
    else
        fsm->cwd.name[1] = '\0';

    send_msg(pcb, fsm, was_root ? msg550 : msg250);
}

FLASHMEM static void cmd_cwd (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    if(!strcmp(arg, ".."))
        cmd_cdup(NULL, pcb, fsm);
    else {

        int ret = 0;

        if(strset_(&fsm->cwd, strlen(arg) + (*arg == '/' ? 1 : strlen(fsm->cwd.name) + 1), NULL)) {
            if(*arg == '/') {
                if(arg[1] == '\0')
                    strcpy(fsm->cwd.name, arg);
                else
                    strcpy(fsm->cwd.name, vfs_fixpath(arg));
            } else
                strcat(strcat(fsm->cwd.name, fsm->cwd.name[1] ? "/" : ""), vfs_fixpath(arg));
        } else
            ret = -1;

        send_msg(pcb, fsm, ret != 0 ? msg550 : msg250);
    }
}

FLASHMEM static void cmd_pwd (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    send_msg(pcb, fsm, msg257PWD, fsm->cwd.name);

//        send_msg(pcb, fsm, msg550);
}

FLASHMEM static void cmd_list_common (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm, int shortlist)
{
    vfs_dir_t *vfs_dir;

    if(!(vfs_dir = vfs_opendir(fsm->cwd.name))) {
        send_msg(pcb, fsm, msg451);
        return;
    }

    if (open_dataconnection(pcb, fsm) != 0) {
        vfs_closedir(vfs_dir);
        return;
    }

    fsm->datafs->vfs_dir = vfs_dir;
    fsm->datafs->vfs_dirent = NULL;
    fsm->state = shortlist ? FTPD_NLST : FTPD_LIST;

    send_msg(pcb, fsm, msg150);
}

FLASHMEM static void cmd_nlst (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    cmd_list_common(arg, pcb, fsm, 1);
}

FLASHMEM static void cmd_list (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    cmd_list_common(arg, pcb, fsm, 0);
}

FLASHMEM static void cmd_retr (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path;
    
    if((path = get_path(arg, pcb, fsm))) {
    
        bool ok = false;
        vfs_file_t *vfs_file;
        vfs_stat_t st;

        if(vfs_stat(path, &st) != 0 || st.st_mode.directory)
            send_msg(pcb, fsm, msg550);
        else if (!(vfs_file = vfs_open(path, "rb")))
            send_msg(pcb, fsm, msg550);
        else {
            send_msg(pcb, fsm, msg150recv, arg, st.st_size);
            if(!(ok = open_dataconnection(pcb, fsm) == 0))
                vfs_close(vfs_file);
        }

        if(path != arg)
            free(path);

        if(ok) {
            fsm->datafs->vfs_file = vfs_file;
            fsm->state = FTPD_RETR;
        }
    }
}

FLASHMEM static void cmd_stor (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path;
    
    if((path = get_path(arg, pcb, fsm))) {
    
        bool ok = false;
        vfs_file_t *vfs_file;

        if(!(vfs_file = vfs_open(path, "wb")))
            send_msg(pcb, fsm, msg550);
        else {
            send_msg(pcb, fsm, msg150stor, arg);
            if(!(ok = open_dataconnection(pcb, fsm) == 0))
                vfs_close(vfs_file);
        }

        if(path != arg)
            free(path);

        if(ok) {
            fsm->datafs->vfs_file = vfs_file;
            fsm->state = FTPD_STOR;
        }
    }
}

FLASHMEM static void cmd_noop (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    send_msg(pcb, fsm, msg200);
}

#if FTP_ENABLE_FTPS

FLASHMEM static void cmd_prot (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    fsm->encrypt = *arg == 'P';

    send_msg(pcb, fsm, msg200);
}

#endif

FLASHMEM static void cmd_site (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    const char *msg = msg502;

    if(arg && !strncmp(arg, "CHMOD ", 6)) {

        char *access = &arg[5], *filename = NULL, *path;

        msg = msg450;

        while(*access && *access == ' ')
            access++;

        if(*access) {

            filename = access;

            while(*filename && *filename != ' ')
                filename++;

            if(*filename)
                *filename++ = '\0';

            while(*filename && *filename == ' ')
                filename++;
        }

        if((path = get_path(filename, pcb, fsm))) {

            vfs_st_mode_t mode = {};

            if(strlen(access) == 4)
                access++;

            *access -= '0';

// if strlen(access) == 4 first character is sticky bit.
//            mode.hidden = (*access & 0b100) == 0; // R
            mode.read_only = (*access & 0b010) == 0; // W
//            mode.system = (*access & 0b001) == 0; // X

            if(vfs_chmod(path, mode, (vfs_st_mode_t){ .read_only = On }) == 0)
                msg = msg200;

            if(path != filename)
                free(path);
        } else
            return;
    }

    send_msg(pcb, fsm, msg);
}

FLASHMEM static void cmd_syst (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    send_msg(pcb, fsm, msg214SYST, "UNIX");
}

FLASHMEM static void cmd_pasv (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    static u16_t port = 4096;

    err_t err;
    struct altcp_pcb *temppcb;

    /* Allocate memory for the structure that holds the state of the connection. */
    if(!(fsm->datafs = init_dataconnection(pcb, fsm)))
        return;

#if FTP_ENABLE_FTPS
    if(!(fsm->datalistenpcb = fsm->encrypt
                               ? altcp_tls_new(tls_config, IPADDR_TYPE_ANY)
                               : altcp_tcp_new_ip_type(IPADDR_TYPE_ANY))) {
#else
    if(!(fsm->datalistenpcb = altcp_tcp_new_ip_type(IPADDR_TYPE_ANY))) {
#endif
        sfifo_close(&fsm->datafs->fifo);
        free(fsm->datafs);
        fsm->datafs = NULL;
        send_msg(pcb, fsm, msg451);
        return;
    }

    do {
        if(++port > 0x7fff)
            port = 4096;
    } while((err = altcp_bind(fsm->datalistenpcb, altcp_get_ip(pcb, true), (fsm->dataport = port)) == ERR_USE));

    if((fsm->passive = err == ERR_OK && !!(temppcb = altcp_listen(fsm->datalistenpcb)))) {

        ip_addr_t *ip = altcp_get_ip(pcb, true);

        fsm->datalistenpcb = temppcb;

        /* Tell TCP that this is the structure we wish to be passed for our callbacks. */
        altcp_arg(fsm->datalistenpcb, fsm->datafs);
        altcp_accept(fsm->datalistenpcb, ftpd_dataconnected);


#if LWIP_IPV4 && LWIP_IPV6
        send_msg(pcb, fsm, msg227, ip4_addr1(&ip->u_addr.ip4), ip4_addr2(&ip->u_addr.ip4), ip4_addr3(&ip->u_addr.ip4), ip4_addr4(&ip->u_addr.ip4), (fsm->dataport >> 8) & 0xff, (fsm->dataport) & 0xff);
#else
        send_msg(pcb, fsm, msg227, ip4_addr1(ip), ip4_addr2(ip), ip4_addr3(ip), ip4_addr4(ip), (fsm->dataport >> 8) & 0xff, (fsm->dataport) & 0xff);
#endif
    } else {
        LWIP_DEBUGF(FTPD_DEBUG, ("cmd_pasv: tcp_listen failed\n"));
        ftpd_dataclose(fsm->datalistenpcb, fsm->datafs);
        fsm->datalistenpcb = NULL;
        fsm->datafs = NULL;
    }
}

FLASHMEM static void cmd_abrt (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    if(fsm->datafs) {
        altcp_arg(fsm->datapcb, NULL);
        altcp_sent(fsm->datapcb, NULL);
        altcp_recv(fsm->datapcb, NULL);
        altcp_abort(pcb);
        sfifo_close(&fsm->datafs->fifo);
        free(fsm->datafs);
        fsm->datafs = NULL;
    }
    fsm->state = FTPD_IDLE;
}

FLASHMEM static void cmd_type (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    LWIP_DEBUGF(FTPD_DEBUG, ("Got TYPE -%s-\n", arg));
    
//  if(strcmp(arg, "I") != 0) {
//      send_msg(pcb, fsm, msg502);
//      return;
//  }
    
    send_msg(pcb, fsm, msg200);
}

FLASHMEM static void cmd_mode (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    LWIP_DEBUGF(FTPD_DEBUG, ("Got MODE -%s-\n", arg));
    send_msg(pcb, fsm, msg502);
}

FLASHMEM static void cmd_rnfr (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    if(fsm->renamefrom)
        free(fsm->renamefrom);

    if((fsm->renamefrom = get_path(arg, pcb, fsm)))  {
        fsm->state = FTPD_RNFR;
        send_msg(pcb, fsm, msg350);
    }
}

FLASHMEM static void cmd_rnto (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path;

    if(fsm->state != FTPD_RNFR || fsm->renamefrom == NULL)
        send_msg(pcb, fsm, msg503);
    else if((path = get_path(arg, pcb, fsm))) {

        fsm->state = FTPD_IDLE;

        send_msg(pcb, fsm, vfs_rename(fsm->renamefrom, path) ? msg450 : msg250);

        if(path != arg)
            free(path);
        free(fsm->renamefrom);
        fsm->renamefrom = NULL;
    }
}

FLASHMEM static void cmd_mkd (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path;

    if((path = get_path(arg, pcb, fsm))) {
        send_msg(pcb, fsm, vfs_mkdir(path /*, VFS_IRWXU | VFS_IRWXG | VFS_IRWXO*/) ? msg550 : msg257, arg);
        if(path != arg)
            free(path);
    }
}

FLASHMEM static void cmd_rmd (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path;

    if((path = get_path(arg, pcb, fsm))) {

        vfs_stat_t st;

        if(vfs_stat(vfs_fixpath(path), &st) != 0 || !st.st_mode.directory)
            send_msg(pcb, fsm, msg550);
        else
            send_msg(pcb, fsm, vfs_rmdir(path) ? msg550 : msg250);

        if(path != arg)
            free(path);
    }
}

FLASHMEM static void cmd_dele (char *arg, struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    char *path;

    if((path = get_path(arg, pcb, fsm))) {

        vfs_stat_t st;

        if(vfs_stat(path, &st) != 0)
            send_msg(pcb, fsm, msg550);
        else if(st.st_mode.directory)
            send_msg(pcb, fsm, msg550);
        else 
            send_msg(pcb, fsm, vfs_unlink(path) ? msg550 : msg250);

        if(path != arg)
            free(path);
    }
}

typedef struct {
    char const *const cmd;
    void (*func) (char *arg, struct altcp_pcb * pcb, ftpd_msgstate_t * fsm);
    const char *msg;
    uint8_t check_busy :1, check_fs: 1;
} ftpd_command_t;

PROGMEM static const ftpd_command_t ftpd_commands[] = {
    { "USER", cmd_user },
    { "PASS", cmd_pass },
    { "PORT", cmd_port },
    { "QUIT", cmd_quit },
    { "CWD",  cmd_cwd,  .check_busy = 1, .check_fs = 0, .msg = msg120 },
    { "CDUP", cmd_cdup, .check_busy = 1, .check_fs = 1, .msg = msg120 },
    { "PWD",  cmd_pwd },
    { "XPWD", cmd_pwd },
    { "NLST", cmd_nlst, .check_busy = 1, .check_fs = 0, .msg = msg120 },
    { "LIST", cmd_list, .check_busy = 1, .check_fs = 0, .msg = msg120 },
    { "RETR", cmd_retr, .check_busy = 1, .check_fs = 1, .msg = msg425 },
    { "STOR", cmd_stor, .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "NOOP", cmd_noop },
    { "SYST", cmd_syst },
    { "ABOR", cmd_abrt },
    { "TYPE", cmd_type },
    { "MODE", cmd_mode },
    { "RNFR", cmd_rnfr, .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "RNTO", cmd_rnto, .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "MKD",  cmd_mkd,  .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "XMKD", cmd_mkd,  .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "RMD",  cmd_rmd,  .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "XRMD", cmd_rmd,  .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "DELE", cmd_dele, .check_busy = 1, .check_fs = 1, .msg = msg450 },
    { "PASV", cmd_pasv },
    { "SITE", cmd_site, .check_busy = 1, .check_fs = 1, .msg = msg450 },
#if FTP_ENABLE_FTPS
    { "AUTH", cmd_noop },
    { "PBSZ", cmd_noop },
    { "PROT", cmd_prot },
#endif
    { NULL }
};

FLASHMEM static void send_msgdata (struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    u16_t len;

    if((len = sfifo_used(&fsm->fifo)) > 0) {

        int i = fsm->fifo.readpos;

        /* We cannot send more data than space available in the send buffer. */
        len = len > altcp_sndbuf(pcb) ? altcp_sndbuf(pcb) : len;

        if((i + len) > fsm->fifo.size) {
            if(altcp_write(pcb, fsm->fifo.buffer + i, (u16_t)(fsm->fifo.size - i), 1) != ERR_OK) {
                LWIP_DEBUGF(FTPD_DEBUG, ("send_msgdata: error writing!\n"));
                return;
            }
            len -= fsm->fifo.size - i;
            fsm->fifo.readpos = 0;
            i = 0;
        }

        if(len && altcp_write(pcb, fsm->fifo.buffer + i, len, 1) != ERR_OK) {
            LWIP_DEBUGF(FTPD_DEBUG, ("send_msgdata: error writing!\n"));
            return;
        }

        fsm->fifo.readpos += len;
    }
}

FLASHMEM static void send_msg (struct altcp_pcb *pcb, ftpd_msgstate_t *fsm, const char *msg, ...)
{
    va_list arg;
    char buffer[1024];
    int len;

    va_start(arg, msg);
    vsprintf(buffer, msg, arg);
    va_end(arg);
    strcat(buffer, "\r\n");

    len = strlen(buffer);
    if (sfifo_space(&fsm->fifo) >= len) {
        LWIP_DEBUGF(FTPD_DEBUG, ("response: %s", buffer));
        sfifo_write(&fsm->fifo, buffer, len);
        send_msgdata(pcb, fsm);
    }
}

FLASHMEM static void ftpd_msgerr (void *arg, err_t err)
{
    ftpd_msgstate_t *fsm = arg;

    LWIP_DEBUGF(FTPD_DEBUG, ("ftpd_msgerr: %s (%i)\n", lwip_strerr(err), err));

    if(fsm != NULL) {

        if(fsm->datafs)
            ftpd_dataclose(fsm->datapcb, fsm->datafs);

        sfifo_close(&fsm->fifo);
//        vfs_close(fsm->vfs);

        if(fsm->renamefrom)
            free(fsm->renamefrom);

        if(fsm->cmd.text)
            free(fsm->cmd.text);

        if(fsm->cwd.name != fsm->_cwd)
            free(fsm->cwd.name);

        free(fsm);
    }
}

FLASHMEM static void ftpd_msgclose (struct altcp_pcb *pcb, ftpd_msgstate_t *fsm)
{
    altcp_arg(pcb, NULL);
    altcp_sent(pcb, NULL);
    altcp_recv(pcb, NULL);

    if(fsm->datafs)
        ftpd_dataclose(fsm->datapcb, fsm->datafs);

    sfifo_close(&fsm->fifo);
//    vfs_close(fsm->vfs);

    if(fsm->renamefrom)
        free(fsm->renamefrom);

    if(fsm->cmd.text)
        free(fsm->cmd.text);

    if(fsm->cwd.name != fsm->_cwd)
        free(fsm->cwd.name);

    free(fsm);

    altcp_close(pcb);
}

FLASHMEM static err_t ftpd_msgsent (void *arg, struct altcp_pcb *pcb, u16_t len)
{
    ftpd_msgstate_t *fsm = arg;

    if((sfifo_used(&fsm->fifo) == 0) && (fsm->state == FTPD_QUIT))
        ftpd_msgclose(pcb, fsm);
    else // if (pcb->state <= ESTABLISHED) // TODO: is this needed?
        send_msgdata(pcb, fsm);

    return ERR_OK;
}

FLASHMEM static err_t ftpd_msgrecv (void *arg, struct altcp_pcb *pcb, struct pbuf *p, err_t err)
{
    ftpd_msgstate_t *fsm = arg;

    if(err == ERR_OK && p != NULL) {

        char *tmp = NULL;

        /* Inform TCP that we have taken the data. */
        altcp_recved(pcb, p->tot_len);

//        LWIP_DEBUGF(FTPD_DEBUG, ("tcp rcvd %d\n", p->tot_len));

        if(fsm->cmd.text || *(char *)(p->payload) != TELNET_IAC  ) { // Ditch initial packet if telnet commands
            if(fsm->cmd.text == NULL)
                fsm->cmd.len = 1;
            fsm->cmd.text = realloc((tmp = fsm->cmd.text), fsm->cmd.len + p->tot_len);
        }

        if(fsm->cmd.text) {

            char cmd[5];
            char *pt = fsm->cmd.text + fsm->cmd.len - 1;

            fsm->cmd.len += p->tot_len;

            struct pbuf *q = p;
            do {
                bcopy(q->payload, pt, q->len);
                pt += q->len;
            } while((q = q->next));

            *pt = '\0';
            if((pt = strchr(fsm->cmd.text, '\n'))) {

                while(((*pt == '\r') || (*pt == '\n')) && pt >= fsm->cmd.text)
                    *pt-- = '\0';

                LWIP_DEBUGF(FTPD_DEBUG, ("query: %s\n", fsm->cmd.text));

                strncpy(cmd, fsm->cmd.text, 4);
                for(pt = cmd; isalpha((uint8_t)*pt) && pt < &cmd[4]; pt++)
                    *pt = toupper(*pt);

                *pt = '\0';

                ftpd_command_t *ftpd_cmd = (ftpd_command_t *)ftpd_commands;
                do {
                    if (!strcmp(ftpd_cmd->cmd, cmd))
                        break;
                } while((++ftpd_cmd)->cmd);

                pt = strlen(fsm->cmd.text) < (strlen(cmd) + 1) ? "" :  &fsm->cmd.text[strlen(cmd) + 1];

                if(ftpd_cmd->func) {
                    if(ftpd_cmd->check_fs && !fs_mounted)
                        send_msg(pcb, fsm, ftpd_cmd->msg);
                    else if(ftpd_cmd->check_busy && stream_is_file())
                        send_msg(pcb, fsm, msg452);
                    else
                        ftpd_cmd->func(pt, pcb, fsm);
                } else
                    send_msg(pcb, fsm, msg502);

                free(fsm->cmd.text);
                fsm->cmd.text = NULL;
            }
        } else if(tmp)
            free(tmp);

        pbuf_free(p);

    } else if(err == ERR_OK && p == NULL)
        ftpd_msgclose(pcb, fsm);

    return ERR_OK;
}

FLASHMEM static err_t ftpd_msgpoll (void *arg, struct altcp_pcb *pcb)
{
    ftpd_msgstate_t *fsm = arg;

    if(fsm) {
        if(fsm->datafs && fsm->datafs->connected) switch(fsm->state) {
            case FTPD_LIST:
                send_next_directory(fsm->datafs, fsm->datapcb, 0);
                break;
            case FTPD_NLST:
                send_next_directory(fsm->datafs, fsm->datapcb, 1);
                break;
            case FTPD_RETR:
            //  send_file(fsm->datafs, fsm->datapcb);
                break;
            default:
                break;
        } else if(fsm->state == FTPD_IDLE && !fsm->welcome && altcp_sndbuf(pcb)) {
            fsm->welcome = true;
            send_msg(pcb, fsm, msg220);
        }
    }

    return ERR_OK;
}

FLASHMEM static err_t ftpd_msgaccept (void *arg, struct altcp_pcb *pcb, err_t err)
{
    LWIP_PLATFORM_DIAG(("ftpd_msgaccept called"));
    ftpd_msgstate_t *fsm;

    /* Allocate memory for the structure that holds the state of the connection. */
    if((fsm = calloc(1, sizeof(ftpd_msgstate_t))) == NULL) {
        LWIP_DEBUGF(FTPD_DEBUG, ("ftpd_msgaccept: Out of memory\n"));
        return ERR_MEM;
    }

    fsm->cwd.base = &fsm->cwdb;
    fsm->cwd.len = fsm->cwdb.len = sizeof(fsm->_cwd) - 1;
    fsm->cwd.name = fsm->cwdb.name = fsm->_cwd;

    /* Initialize the structure. */
    if(sfifo_init(&fsm->fifo, 2000) != 0) {
        free(fsm);
        return ERR_MEM;
    }

    if(fsm->vfs != NULL) {
        sfifo_close(&fsm->fifo);
        free(fsm);
        return ERR_CLSD;
    }

    fsm->state = FTPD_IDLE;
    strcpy(fsm->_cwd, "/");

    /* Tell TCP that this is the structure we wish to be passed for our callbacks. */
    altcp_arg(pcb, fsm);

    /* Tell TCP that we wish to be informed of incoming data by a call
       to the ftpd_msgrecv() function. */
    altcp_recv(pcb, ftpd_msgrecv);

    /* Tell TCP that we wish be to informed of data that has been
       successfully sent by a call to the ftpd_sent() function. */
    altcp_sent(pcb, ftpd_msgsent);
    altcp_err(pcb, ftpd_msgerr);
    altcp_poll(pcb, ftpd_msgpoll, FTPD_POLL_INTERVAL);

    if((fsm->welcome = !!altcp_sndbuf(pcb)))
        send_msg(pcb, fsm, msg220);

    return ERR_OK;
}

FLASHMEM void ftpd_poll (void)
{
#if FTP_TXPOLL
    if(poll.pcb) {
        send_file(poll.fsd, poll.pcb);
        poll.pcb = NULL;
    }
#endif
}

FLASHMEM static bool ftp_check_mounts (void)
{
    vfs_drive_t *drive;
    vfs_drives_t *drives;
    fs_mounted = false;
    if((drives = vfs_drives_open())) {
        do {
            if((drive = vfs_drives_read(drives, false)))
                fs_mounted = !drive->mode.read_only;
        } while(!fs_mounted && drive);
        vfs_drives_close(drives);
    }

    return fs_mounted;
}

FLASHMEM static void onMount (const char *path, const vfs_t *fs, vfs_st_mode_t mode)
{
    if(!(mode.hidden || mode.read_only))
        fs_mounted = true;

    if(on_vfs_mount)
        on_vfs_mount(path, fs, mode);
}

FLASHMEM static void onUnmount (const char *path)
{
    if(on_vfs_unmount)
        on_vfs_unmount(path);

    fs_mounted = ftp_check_mounts();
}

FLASHMEM static err_t ftpd_init_pcb (struct altcp_pcb *pcb, u16_t port)
{
    err_t err = ERR_USE;

    if(pcb && (err = altcp_bind(pcb, IP_ANY_TYPE, port)) == ERR_OK) {

        vfs_load_plugin(vfs_default_fs);

        pcb = altcp_listen(pcb);
        altcp_accept(pcb, ftpd_msgaccept);

        on_vfs_mount = vfs.on_mount;
        vfs.on_mount = onMount;

        on_vfs_unmount = vfs.on_unmount;
        vfs.on_unmount = onUnmount;

#if FS_ENABLE & FS_SDCARD
        sdcard_getfs(); // try to mount SD card
#endif

        fs_mounted = ftp_check_mounts();
    }

    return err;
}

FLASHMEM bool ftpd_init (uint16_t port)
{
    err_t err;
    struct altcp_pcb *pcb = altcp_tcp_new_ip_type(IPADDR_TYPE_ANY);

    err = ftpd_init_pcb(pcb, port);

    return err == ERR_OK;
}

#if FTP_ENABLE_FTPS

FLASHMEM bool ftpd_inits (struct altcp_tls_config *conf, uint16_t port)
{
    err_t err = ERR_VAL;
#if LWIP_ALTCP_TLS
    struct altcp_pcb *pcb_tls = altcp_tls_new((tls_config = conf), IPADDR_TYPE_ANY);
    LWIP_ASSERT("ftpd_inits: altcp_tls_new failed", pcb_tls != NULL);
    err = ftpd_init_pcb(pcb_tls, port);
#else /* LWIP_ALTCP_TLS */
    LWIP_UNUSED_ARG(conf);
#endif /* LWIP_ALTCP_TLS */

    return err == ERR_OK;
}

#endif //  FTP_ENABLE_FTPS

#endif // FTP_ENABLE
