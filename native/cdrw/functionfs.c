#define _GNU_SOURCE
#include "functionfs.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "media.h"
#include "scsi.h"

#define CBW_SIZE 31u
#define CSW_SIZE 13u
#define CBW_SIGNATURE 0x43425355u
#define CSW_SIGNATURE 0x53425355u
#define IO_SIZE (64u * 1024u)
#define MAX_SOURCE_SECTOR 2352u

/* FunctionFS assigns endpoint numbers. ep1 is IN and ep2 is OUT by descriptor order. */
#define IFACE 9, USB_DT_INTERFACE, 0, 0, 2, USB_CLASS_MASS_STORAGE, 6, 0x50, 1
#define BULK(addr, lo, hi) 7, USB_DT_ENDPOINT, addr, USB_ENDPOINT_XFER_BULK, lo, hi, 0
#define SS_COMP 6, USB_DT_SS_ENDPOINT_COMP, 0, 0, 0, 0
#define LE32(v) (v) & 0xff, ((v) >> 8) & 0xff, ((v) >> 16) & 0xff, ((v) >> 24) & 0xff
static const uint8_t descriptors[] = {
    LE32(FUNCTIONFS_DESCRIPTORS_MAGIC_V2), LE32(24 + 23 + 23 + 35),
    LE32(FUNCTIONFS_HAS_FS_DESC | FUNCTIONFS_HAS_HS_DESC | FUNCTIONFS_HAS_SS_DESC),
    LE32(3), LE32(3), LE32(5),
    IFACE, BULK(0x81, 64, 0), BULK(0x02, 64, 0),
    IFACE, BULK(0x81, 0, 2), BULK(0x02, 0, 2),
    IFACE, BULK(0x81, 0, 4), SS_COMP, BULK(0x02, 0, 4), SS_COMP,
};
static const uint8_t strings[] = {
    LE32(FUNCTIONFS_STRINGS_MAGIC), LE32(18 + sizeof("PhoneStick CD-RW")),
    LE32(1), LE32(1), 0x09, 0x04,
    'P', 'h', 'o', 'n', 'e', 'S', 't', 'i', 'c', 'k', ' ', 'C', 'D', '-', 'R', 'W', 0,
};

struct transport {
    int in;
    int out;
    atomic_bool enabled;
    atomic_bool stopping;
    atomic_bool stopped;
    atomic_uint epoch;
    atomic_uint worker_epoch;
    uint8_t io[IO_SIZE + MAX_SOURCE_SECTOR];
    uint8_t response[SCSI_MAX_IN_RESPONSE];
};

struct command {
    uint8_t cdb[SCSI_CDB_MAX];
    uint32_t tag;
    uint32_t length;
    uint32_t done;
    bool in;
    uint8_t status;
};

static volatile sig_atomic_t interrupted;

static void stop_signal(int sig)
{
    (void)sig;
    interrupted = 1;
}

/* Interrupt synchronous gadget I/O after a reset, disconnect or stop. */
static void wake_signal(int sig)
{
    (void)sig;
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put_le32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8 * i));
}

static uint32_t smaller(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static bool current(const struct transport *usb, unsigned epoch)
{
    return atomic_load(&usb->enabled) && atomic_load(&usb->epoch) == epoch &&
           !atomic_load(&usb->stopping);
}

static ssize_t receive(struct transport *usb, unsigned epoch, void *dest, size_t len)
{
    while (current(usb, epoch)) {
        ssize_t n = read(usb->out, dest, len);
        if (n >= 0 || errno != EINTR) return n;
    }
    return -1;
}

static bool transmit(struct transport *usb, unsigned epoch, const void *src, size_t len)
{
    while (current(usb, epoch)) {
        ssize_t n = write(usb->in, src, len);
        if (n >= 0 || errno != EINTR) return n == (ssize_t)len;
    }
    return false;
}

static uint32_t packet_size(int ep)
{
    struct usb_endpoint_descriptor desc;
    if (ioctl(ep, FUNCTIONFS_ENDPOINT_DESC, &desc) == 0) {
        const uint8_t *p = (const uint8_t *)&desc.wMaxPacketSize;
        unsigned size = p[0] | (unsigned)p[1] << 8;
        if (size != 0) return size;
    }
    /* Android's older downstream FunctionFS trees can lack ENDPOINT_DESC. */
    return 64;
}

static bool finish(struct transport *usb, unsigned epoch, const struct command *cmd)
{
    uint8_t csw[CSW_SIZE];
    if (cmd->in && cmd->done < cmd->length && cmd->done % packet_size(usb->in) == 0 &&
        !transmit(usb, epoch, usb->response, 0)) return false;
    put_le32(csw, CSW_SIGNATURE);
    put_le32(csw + 4, cmd->tag);
    put_le32(csw + 8, cmd->length - cmd->done);
    csw[12] = cmd->status;
    return transmit(usb, epoch, csw, sizeof(csw));
}

static bool read_sectors(struct transport *usb, unsigned epoch, struct command *cmd)
{
    uint32_t lba, blocks;
    if (!scsi_read_params(cmd->cdb, &lba, &blocks)) {
        cmd->status = 1;
        return true;
    }
    if ((!cmd->in && blocks != 0) || (uint64_t)blocks * SCSI_SECTOR_SIZE > cmd->length) {
        cmd->status = 2;
        return true;
    }
    bool virtual_lba = lba >= media_get()->capacity_lba;
    while (blocks > 0) {
        uint32_t count = smaller(blocks, IO_SIZE / SCSI_SECTOR_SIZE);
        uint32_t bytes = count * SCSI_SECTOR_SIZE;
        if (virtual_lba) {
            memset(usb->io, 0, bytes);
        } else if (!media_read_blocks(lba, usb->io, count)) {
            scsi_set_sense(0x03, 0x11, 0);
            cmd->status = 1;
            break;
        }
        if (!transmit(usb, epoch, usb->io, bytes)) return false;
        cmd->done += bytes;
        blocks -= count;
        lba += count;
    }
    return true;
}

static bool write_sectors(struct transport *usb, unsigned epoch, struct command *cmd)
{
    uint32_t lba = 0, blocks = 0, source_size = 0;
    bool discard = false;
    if (cmd->in && cmd->length > 0) {
        cmd->status = 2;
        return true;
    }
    if (!scsi_write_params(cmd->cdb, cmd->length, &lba, &blocks, &source_size, &discard)) {
        cmd->status = 1;
    } else if ((uint64_t)blocks * source_size != cmd->length ||
               (blocks && (source_size == 0 || source_size > MAX_SOURCE_SECTOR))) {
        cmd->status = 2;
    }
    uint32_t remaining = cmd->length;
    uint32_t carry = 0;
    while (remaining > 0) {
        uint32_t wanted = smaller(remaining, IO_SIZE);
        ssize_t n = receive(usb, epoch, usb->io + carry, wanted);
        if (n < 0) return false;
        if (n != (ssize_t)wanted) {
            cmd->status = 2;
            break;
        }
        remaining -= wanted;
        if (cmd->status != 0) continue;
        if (discard) {
            cmd->done += wanted;
            continue;
        }
        /* USB requests stay packet-aligned. Carry partial XA sectors to the next request. */
        uint32_t count = (wanted + carry) / source_size;
        if (count && !scsi_write_data(lba, usb->io, count, source_size)) {
            cmd->status = 1;
            carry = 0;
            continue;
        }
        uint32_t bytes = count * source_size;
        lba += count;
        cmd->done += bytes;
        carry = wanted + carry - bytes;
        if (carry) memmove(usb->io, usb->io + bytes, carry);
    }
    return true;
}

static bool parameter_command(struct transport *usb, unsigned epoch, struct command *cmd)
{
    if (cmd->length <= SCSI_MAX_OUT_PARAMS) {
        ssize_t n = receive(usb, epoch, usb->io, cmd->length);
        if (n < 0) return false;
        if (n != (ssize_t)cmd->length) {
            cmd->status = 2;
        } else if (scsi_out_command(cmd->cdb, usb->io, cmd->length) < 0) {
            cmd->status = 1;
        } else {
            cmd->done = cmd->length;
        }
        return true;
    }
    uint32_t remaining = cmd->length;
    while (remaining > 0) {
        uint32_t wanted = smaller(remaining, IO_SIZE);
        ssize_t n = receive(usb, epoch, usb->io, wanted);
        if (n < 0) return false;
        if (n != (ssize_t)wanted) {
            cmd->status = 2;
            return true;
        }
        remaining -= wanted;
    }
    scsi_set_sense(0x05, 0x24, 0);
    cmd->status = 1;
    return true;
}

static bool run_command(struct transport *usb, unsigned epoch, struct command *cmd)
{
    if (scsi_is_read_command(cmd->cdb[0]) && (cmd->in || cmd->length == 0))
        return read_sectors(usb, epoch, cmd);
    if (scsi_is_write_command(cmd->cdb[0])) return write_sectors(usb, epoch, cmd);
    if (!cmd->in && cmd->length > 0) return parameter_command(usb, epoch, cmd);

    uint32_t capacity = smaller(cmd->length, sizeof(usb->response));
    int32_t size = scsi_in_command(cmd->cdb, usb->response, capacity);
    if (size < 0) {
        cmd->status = 1;
        return true;
    }
    uint32_t bytes = smaller((uint32_t)size, cmd->length);
    if (bytes > sizeof(usb->response)) return false;
    if (bytes && !transmit(usb, epoch, usb->response, bytes)) return false;
    cmd->done = bytes;
    return true;
}

static void halt_bulk(const struct transport *usb)
{
    uint8_t unused;
    /* A reverse-direction operation is FunctionFS's bulk endpoint halt API. */
    (void)read(usb->in, &unused, 0);
    (void)write(usb->out, &unused, 0);
}

static bool transaction(struct transport *usb, unsigned epoch)
{
    uint8_t cbw[1024];
    ssize_t n = receive(usb, epoch, cbw, sizeof(cbw));
    if (n < 0) return false;
    if (n != CBW_SIZE || get_le32(cbw) != CBW_SIGNATURE || (cbw[12] & 0x7f) ||
        cbw[13] != 0 || cbw[14] == 0 || cbw[14] > SCSI_CDB_MAX) {
        if (current(usb, epoch)) halt_bulk(usb);
        return false;
    }
    struct command cmd = {
        .tag = get_le32(cbw + 4), .length = get_le32(cbw + 8), .in = (cbw[12] & 0x80) != 0,
    };
    memcpy(cmd.cdb, cbw + 15, cbw[14]);
    return run_command(usb, epoch, &cmd) && finish(usb, epoch, &cmd);
}

static void *bulk_worker(void *arg)
{
    struct transport *usb = arg;
    unsigned epoch = 0;
    bool failed = false;
    while (!atomic_load(&usb->stopping)) {
        unsigned next = atomic_load(&usb->epoch);
        if (next != epoch) {
            scsi_bot_reset();
            epoch = next;
            atomic_store(&usb->worker_epoch, epoch);
            failed = false;
        }
        if (failed || !current(usb, epoch)) {
            struct timespec delay = { .tv_nsec = 10000000 };
            nanosleep(&delay, NULL);
            continue;
        }
        scsi_task();
        failed = !transaction(usb, epoch);
    }
    atomic_store(&usb->stopped, true);
    return NULL;
}

static void set_epoch(struct transport *usb, pthread_t worker, bool enabled)
{
    atomic_store(&usb->enabled, enabled);
    atomic_fetch_add(&usb->epoch, 1);
    pthread_kill(worker, SIGUSR1);
}

static void setup_request(int control, const struct usb_ctrlrequest *req,
                          struct transport *usb, pthread_t worker)
{
    const uint8_t *raw = (const uint8_t *)req;
    unsigned length = raw[6] | (unsigned)raw[7] << 8;
    /* FunctionFS rewrites wIndex to the local interface number. */
    bool valid = req->wValue == 0 && req->wIndex == 0;
    uint8_t lun = 0;
    if (valid && req->bRequestType == 0xa1 && req->bRequest == 0xfe && length == 1) {
        (void)write(control, &lun, 1);
    } else if (valid && req->bRequestType == 0x21 && req->bRequest == 0xff && length == 0) {
        set_epoch(usb, worker, true);
        (void)read(control, &lun, 0);
    } else if (req->bRequestType & USB_DIR_IN) {
        (void)read(control, &lun, 0);
    } else {
        (void)write(control, &lun, 0);
    }
}

static int open_endpoint(int directory, const char *name)
{
    int fd = openat(directory, name, O_RDWR | O_CLOEXEC);
    if (fd < 0) perror(name);
    return fd;
}

int functionfs_serve(const char *mountpoint, const char *ready_path)
{
    struct sigaction action = { .sa_handler = stop_signal };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL)) return 1;
    action.sa_handler = wake_signal;
    if (sigaction(SIGUSR1, &action, NULL)) return 1;

    int directory = open(mountpoint, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        perror(mountpoint);
        return 1;
    }
    struct transport usb = { .in = -1, .out = -1 };
    int result = 1;
    int control = open_endpoint(directory, "ep0");
    if (control < 0) goto out;
    if (write(control, descriptors, sizeof(descriptors)) != sizeof(descriptors) ||
        write(control, strings, sizeof(strings)) != sizeof(strings)) {
        perror("FunctionFS descriptors");
        goto out;
    }
    usb.in = open_endpoint(directory, "ep1");
    usb.out = open_endpoint(directory, "ep2");
    if (usb.in < 0 || usb.out < 0) goto out;

    pthread_t worker;
    int error = pthread_create(&worker, NULL, bulk_worker, &usb);
    if (error) {
        fprintf(stderr, "FunctionFS worker: %s\n", strerror(error));
        goto out;
    }
    int ready = open(ready_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (ready < 0) {
        perror(ready_path);
        goto stop_worker;
    }
    close(ready);
    result = 0;
    while (!interrupted) {
        if (atomic_load(&usb.worker_epoch) != atomic_load(&usb.epoch)) pthread_kill(worker, SIGUSR1);
        struct pollfd wait = { .fd = control, .events = POLLIN };
        int n = poll(&wait, 1, 100);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || (n > 0 && !(wait.revents & POLLIN))) {
            result = 1;
            break;
        }
        if (n == 0) continue;
        struct usb_functionfs_event event;
        ssize_t size = read(control, &event, sizeof(event));
        if (size < 0 && (errno == EINTR || errno == EIDRM)) continue;
        if (size != sizeof(event)) {
            result = 1;
            break;
        }
        switch (event.type) {
            case FUNCTIONFS_ENABLE: set_epoch(&usb, worker, true); break;
            case FUNCTIONFS_DISABLE:
            case FUNCTIONFS_UNBIND: set_epoch(&usb, worker, false); break;
            case FUNCTIONFS_SETUP: setup_request(control, &event.u.setup, &usb, worker); break;
            default: break;
        }
    }
stop_worker:
    atomic_store(&usb.stopping, true);
    while (!atomic_load(&usb.stopped)) {
        pthread_kill(worker, SIGUSR1);
        struct timespec delay = { .tv_nsec = 10000000 };
        nanosleep(&delay, NULL);
    }
    pthread_join(worker, NULL);
out:
    if (usb.out >= 0) close(usb.out);
    if (usb.in >= 0) close(usb.in);
    if (control >= 0) close(control);
    close(directory);
    return result;
}
