// SPDX-License-Identifier: MIT
/*
 * usbnet-host: Asynchronous zero-copy USBFS bulk URB bridge to a Linux TUN device.
 * Pairs with the usb-networking.ko xHCI DbC target module on the peer machine.
 */
#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <linux/usbdevice_fs.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define Q 32
#define BS 65536
#define MTU 64000

static volatile sig_atomic_t stop;
static char opt_ifname[IFNAMSIZ] = "usbnet0";
static char opt_port[64] = "";
static char opt_serial[64] = "";
static char opt_product[64] = "USBNet";
static unsigned int opt_vid = 0x1d6b;
static unsigned int opt_pid = 0x0012;

static void stopping(int signo)
{
	(void)signo;
	stop = 1;
}

static double stamp(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static int read_int(const char *dir, const char *file, int base)
{
	char path[512], line[64];
	int n = snprintf(path, sizeof(path), "%s/%s", dir, file);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -1;
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	int v = fgets(line, sizeof(line), f) ? (int)strtol(line, NULL, base) : -1;
	fclose(f);
	return v;
}

static int read_str(const char *dir, const char *file, char *out, size_t cap)
{
	char path[512];
	int r = snprintf(path, sizeof(path), "%s/%s", dir, file);
	if (r < 0 || (size_t)r >= sizeof(path))
		return 0;
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	if (!fgets(out, cap, f)) {
		fclose(f);
		return 0;
	}
	fclose(f);
	size_t n = strlen(out);
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		out[--n] = '\0';
	return 1;
}

static int try_open_sysfs(const char *name)
{
	char dir[256], ifdir[320], prod[128], ser[128], devpath[64];
	int r1 = snprintf(dir, sizeof(dir), "/sys/bus/usb/devices/%s", name);
	if (r1 < 0 || (size_t)r1 >= sizeof(dir))
		return -1;

	int bus = read_int(dir, "busnum", 10);
	int dev = read_int(dir, "devnum", 10);
	if (bus < 1 || dev < 1)
		return -1;
	if ((unsigned int)read_int(dir, "idVendor", 16) != opt_vid ||
	    (unsigned int)read_int(dir, "idProduct", 16) != opt_pid)
		return -1;
	if (!read_str(dir, "product", prod, sizeof(prod)) || strcmp(prod, opt_product) != 0)
		return -1;
	if (opt_serial[0] &&
	    (!read_str(dir, "serial", ser, sizeof(ser)) || strcmp(ser, opt_serial) != 0))
		return -1;

	int r2 = snprintf(ifdir, sizeof(ifdir), "%s/%s:1.0", dir, name);
	if (r2 < 0 || (size_t)r2 >= sizeof(ifdir))
		return -1;
	if (read_int(ifdir, "bInterfaceClass", 16) != 0xdc ||
	    read_int(ifdir, "bInterfaceSubClass", 16) != 2 ||
	    read_int(ifdir, "bInterfaceProtocol", 16) != 0)
		return -1;

	snprintf(devpath, sizeof(devpath), "/dev/bus/usb/%03d/%03d", bus, dev);
	int fd = open(devpath, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -1;

	unsigned char desc[18];
	int iface = 0;
	if (read(fd, desc, sizeof(desc)) != sizeof(desc) ||
	    (unsigned int)(desc[8] | (desc[9] << 8)) != opt_vid ||
	    (unsigned int)(desc[10] | (desc[11] << 8)) != opt_pid ||
	    read_int(dir, "devnum", 10) != dev ||
	    ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
		close(fd);
		return -1;
	}

	fprintf(stderr, "Claimed %s (port %s, %d Mbps)\n",
		devpath, name, read_int(dir, "speed", 10));
	return fd;
}

static int connect_usb(void)
{
	if (opt_port[0])
		return try_open_sysfs(opt_port);

	DIR *d = opendir("/sys/bus/usb/devices");
	if (!d)
		return -1;
	struct dirent *ent;
	int fd = -1;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.' || strchr(ent->d_name, ':') ||
		    strncmp(ent->d_name, "usb", 3) == 0)
			continue;
		fd = try_open_sysfs(ent->d_name);
		if (fd >= 0)
			break;
	}
	closedir(d);
	return fd;
}

static int create_tun(void)
{
	int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", opt_ifname);
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI | IFF_TUN_EXCL;
	if (fd < 0 || ioctl(fd, TUNSETIFF, &ifr) < 0) {
		perror("TUNSETIFF");
		exit(1);
	}
	return fd;
}

static int ip_frame_len(const uint8_t *p, int n)
{
	if (n < 20)
		return -1;
	int ver = p[0] >> 4;
	if (ver == 4) {
		int len = (p[2] << 8) | p[3];
		return (len >= 20 && len <= MTU) ? len : -1;
	}
	if (ver == 6) {
		if (n < 40)
			return -1;
		int len = 40 + ((p[4] << 8) | p[5]);
		return (len >= 40 && len <= MTU) ? len : -1;
	}
	return -1;
}

static int send_urb(int fd, struct usbdevfs_urb *u, int size)
{
	u->buffer_length = size;
	if (ioctl(fd, USBDEVFS_SUBMITURB, u) < 0) {
		perror("SUBMITURB");
		return -1;
	}
	return 0;
}

static int session(int fd, int tun, int out, int in, double duration)
{
	struct usbdevfs_urb urb[2 * Q] = {0}, *freeq[Q];
	int avail = 0, rc = 1, run = (tun >= 0), en = 1, copied = 0;
	uint64_t tx = 0, rx = 0, drops = 0;
	struct pollfd fds[2] = {{fd, POLLOUT, 0}, {tun, POLLIN, 0}};

	for (int i = 0; i < 2 * Q; i++) {
		urb[i].type = USBDEVFS_URB_TYPE_BULK;
		urb[i].endpoint = (i < Q ? 1 : 0x81);
		urb[i].buffer = mmap(NULL, BS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (urb[i].buffer == MAP_FAILED) {
			urb[i].buffer = mmap(NULL, BS, PROT_READ | PROT_WRITE,
					     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
			if (urb[i].buffer == MAP_FAILED) {
				perror("mmap");
				goto end;
			}
			copied++;
		}
	}
	if (copied)
		fprintf(stderr, "Using USBFS copy fallback for %d/%d buffers\n", copied, 2 * Q);

	for (int i = 0; i < 2 * Q; i++) {
		if (i < Q && run)
			freeq[avail++] = &urb[i];
		else if ((i < Q ? out : in) && send_urb(fd, &urb[i], BS))
			goto end;
	}
	if (run && ioctl(tun, TUNSETCARRIER, &en) < 0) {
		perror("carrier");
		goto end;
	}

	double start = stamp(), next = start + 1, prev = start;
	uint64_t lasttx = 0, lastrx = 0;
	while (!stop) {
		fds[1].events = avail ? POLLIN : 0;
		if (poll(fds, run ? 2 : 1, 100) < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			goto end;
		}
		if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
			goto end;
		for (int i = 0; i < Q * 2; i++) {
			struct usbdevfs_urb *u;
			if (ioctl(fd, USBDEVFS_REAPURBNDELAY, &u) < 0) {
				if (errno == EAGAIN)
					break;
				perror("REAP");
				goto end;
			}
			int n = u->actual_length;
			if (u->status == -ESHUTDOWN || u->status == -ENODEV)
				goto end;
			if (u->status || n < 0 || n > BS || (!run && n != BS) ||
			    (u->endpoint == 1 && n != u->buffer_length)) {
				fprintf(stderr, "USB ep=%02x status=%d actual=%d\n",
					u->endpoint, u->status, n);
				goto end;
			}
			if (u->endpoint == 1) {
				tx += n;
				if (run) {
					freeq[avail++] = u;
					continue;
				}
			} else {
				rx += n;
				if (run) {
					const uint8_t *p = u->buffer;
					int len = ip_frame_len(p, n);
					if (len < 0 || n != len + (!(len % 1024)) ||
					    write(tun, p, len) != len)
						drops++;
				}
			}
			if (send_urb(fd, u, BS))
				goto end;
		}
		while (avail > 0 && (fds[1].revents & POLLIN)) {
			struct usbdevfs_urb *u = freeq[avail - 1];
			uint8_t *p = u->buffer;
			int n = read(tun, p, BS);
			if (n < 0) {
				if (errno == EAGAIN || errno == EINTR)
					break;
				perror("tun");
				goto end;
			}
			int len = ip_frame_len(p, n);
			if (len < 0 || len != n) {
				drops++;
				continue;
			}
			if (!(n % 1024))
				p[n++] = 0;
			if (send_urb(fd, u, n))
				goto end;
			avail--;
		}
		double now = stamp();
		if (!run && now >= next) {
			printf("%.3fs OUT %.4f Gbit/s IN %.4f Gbit/s\n", now - start,
			       (tx - lasttx) * 8e-9 / (now - prev),
			       (rx - lastrx) * 8e-9 / (now - prev));
			fflush(stdout);
			lasttx = tx;
			lastrx = rx;
			prev = now;
			next += 1;
		}
		if (!run && now - start >= duration) {
			printf("RAW %.4fs OUT %lu bytes %.5f Gbit/s IN %lu bytes %.5f Gbit/s\n",
			       now - start, tx, tx * 8e-9 / (now - start), rx,
			       rx * 8e-9 / (now - start));
			rc = (!tx && out) || (!rx && in);
			goto end;
		}
	}
	rc = 0;
end:
	if (run) {
		en = 0;
		ioctl(tun, TUNSETCARRIER, &en);
		fprintf(stderr, "session TX=%lu RX=%lu drops=%lu\n", tx, rx, drops);
	}
	for (int i = 0; i < 2 * Q; i++)
		if (urb[i].buffer && urb[i].buffer != MAP_FAILED)
			munmap(urb[i].buffer, BS);
	close(fd);
	return rc;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options] [in|out|both SECONDS]\n"
		"  -i, --ifname NAME   TUN interface name (default: usbnet0)\n"
		"  -p, --port PORT     Pin to sysfs USB port (e.g. 2-3); default: auto-detect\n"
		"  -s, --serial STR    Require matching USB serial string\n"
		"  -P, --product STR   Match USB product string (default: USBNet)\n"
		"  -v, --vid HEX       USB vendor ID (default: 1d6b)\n"
		"  -d, --pid HEX       USB product ID (default: 0012)\n",
		prog);
}

int main(int argc, char **argv)
{
	static const struct option longopts[] = {
		{"ifname", required_argument, 0, 'i'},
		{"port", required_argument, 0, 'p'},
		{"serial", required_argument, 0, 's'},
		{"product", required_argument, 0, 'P'},
		{"vid", required_argument, 0, 'v'},
		{"pid", required_argument, 0, 'd'},
		{"help", no_argument, 0, 'h'},
		{0, 0, 0, 0},
	};
	int c;
	while ((c = getopt_long(argc, argv, "i:p:s:P:v:d:h", longopts, NULL)) != -1) {
		switch (c) {
		case 'i': snprintf(opt_ifname, sizeof(opt_ifname), "%s", optarg); break;
		case 'p': snprintf(opt_port, sizeof(opt_port), "%s", optarg); break;
		case 's': snprintf(opt_serial, sizeof(opt_serial), "%s", optarg); break;
		case 'P': snprintf(opt_product, sizeof(opt_product), "%s", optarg); break;
		case 'v': opt_vid = (unsigned int)strtoul(optarg, NULL, 16); break;
		case 'd': opt_pid = (unsigned int)strtoul(optarg, NULL, 16); break;
		case 'h': usage(argv[0]); return 0;
		default: usage(argv[0]); return 2;
		}
	}

	signal(SIGTERM, stopping);
	signal(SIGINT, stopping);

	int rem = argc - optind;
	if (rem == 2) {
		const char *mode = argv[optind];
		double secs = atof(argv[optind + 1]);
		int in = !strcmp(mode, "in") || !strcmp(mode, "both");
		int out = !strcmp(mode, "out") || !strcmp(mode, "both");
		if ((!in && !out) || secs <= 0) {
			usage(argv[0]);
			return 2;
		}
		int fd = connect_usb();
		if (fd < 0) {
			fprintf(stderr, "USBNet interface unavailable\n");
			return 1;
		}
		return session(fd, -1, out, in, secs);
	}
	if (rem != 0) {
		usage(argv[0]);
		return 2;
	}

	int tun = create_tun(), off = 0;
	ioctl(tun, TUNSETCARRIER, &off);
	while (!stop) {
		int fd = connect_usb();
		if (fd >= 0)
			session(fd, tun, 1, 1, 0);
		if (!stop)
			usleep(250000);
	}
	close(tun);
	return 0;
}
