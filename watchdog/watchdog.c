#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <linux/bpf.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static void write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write(fd, val, strlen(val));
        close(fd);
    }
}

static void write_buf(const char *path, const unsigned char *buf, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(fd);
}

static unsigned char *read_file_ram(const char *path, size_t *out_len) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return NULL;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    unsigned char *buf = malloc((size_t)st.st_size);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0, total = (size_t)st.st_size;
    while (off < total) {
        ssize_t n = read(fd, buf + off, total - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(fd);
    *out_len = off;
    return buf;
}

static void kmsg(const char *msg) {
    int fd = open("/dev/kmsg", O_WRONLY);
    if (fd >= 0) {
        write(fd, msg, strlen(msg));
        close(fd);
    }
}

static int file_nonempty(const char *path) {
    char buf[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] != '\n' && buf[i] != '\r' && buf[i] != ' ' && buf[i] != '\t')
            return 1;
    }
    return 0;
}

static void bring_up_usb0(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "usb0", IFNAMSIZ - 1);

    struct sockaddr_in *addr = (struct sockaddr_in *)&ifr.ifr_addr;
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = inet_addr("172.16.42.1");
    ioctl(fd, SIOCSIFADDR, &ifr);

    addr->sin_addr.s_addr = inet_addr("255.255.255.0");
    ioctl(fd, SIOCSIFNETMASK, &ifr);

    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= (IFF_UP | IFF_RUNNING);
        ioctl(fd, SIOCSIFFLAGS, &ifr);
    }
    close(fd);
}

static void join2(char *dst, const char *a, const char *b) {
    size_t la = strlen(a);
    memcpy(dst, a, la);
    strcpy(dst + la, b);
}

static void setup_usb_ncm(void) {
    const char *cfg = "/config";
    struct stat st;
    if (stat("/config/usb_gadget", &st) != 0) {
        mkdir("/sys/kernel/config", 0755);
        mount("none", "/sys/kernel/config", "configfs", 0, NULL);
        cfg = "/sys/kernel/config";
    }

    char p[256], link_dst[256];
    join2(p, cfg, "/usb_gadget/wd_g1"); mkdir(p, 0755);
    join2(p, cfg, "/usb_gadget/wd_g1/idVendor"); write_str(p, "0x18d1\n");
    join2(p, cfg, "/usb_gadget/wd_g1/idProduct"); write_str(p, "0xd001\n");
    join2(p, cfg, "/usb_gadget/wd_g1/bcdUSB"); write_str(p, "0x0200\n");
    join2(p, cfg, "/usb_gadget/wd_g1/bDeviceClass"); write_str(p, "0xEF\n");
    join2(p, cfg, "/usb_gadget/wd_g1/bDeviceSubClass"); write_str(p, "0x02\n");
    join2(p, cfg, "/usb_gadget/wd_g1/bDeviceProtocol"); write_str(p, "0x01\n");

    join2(p, cfg, "/usb_gadget/wd_g1/strings/0x409"); mkdir(p, 0755);
    join2(p, cfg, "/usb_gadget/wd_g1/strings/0x409/serialnumber"); write_str(p, "2a580689-wd\n");
    join2(p, cfg, "/usb_gadget/wd_g1/strings/0x409/manufacturer"); write_str(p, "JikkaOS\n");
    join2(p, cfg, "/usb_gadget/wd_g1/strings/0x409/product"); write_str(p, "Android17-6.17-Watchdog\n");

    join2(p, cfg, "/usb_gadget/wd_g1/configs/c.1"); mkdir(p, 0755);
    join2(p, cfg, "/usb_gadget/wd_g1/configs/c.1/strings/0x409"); mkdir(p, 0755);
    join2(p, cfg, "/usb_gadget/wd_g1/configs/c.1/strings/0x409/configuration"); write_str(p, "NCM+ACM\n");
    join2(p, cfg, "/usb_gadget/wd_g1/configs/c.1/MaxPower"); write_str(p, "500\n");

    join2(p, cfg, "/usb_gadget/wd_g1/functions/ncm.usb0"); mkdir(p, 0755);
    join2(p, cfg, "/usb_gadget/wd_g1/functions/ncm.usb0/host_addr"); write_str(p, "02:11:22:33:44:56\n");
    join2(p, cfg, "/usb_gadget/wd_g1/functions/ncm.usb0/dev_addr"); write_str(p, "02:11:22:33:44:55\n");
    join2(p, cfg, "/usb_gadget/wd_g1/functions/ncm.usb0");
    join2(link_dst, cfg, "/usb_gadget/wd_g1/configs/c.1/ncm.usb0");
    symlink(p, link_dst);

    join2(p, cfg, "/usb_gadget/wd_g1/functions/acm.usb0"); mkdir(p, 0755);
    join2(p, cfg, "/usb_gadget/wd_g1/functions/acm.usb0");
    join2(link_dst, cfg, "/usb_gadget/wd_g1/configs/c.1/acm.usb0");
    symlink(p, link_dst);

    join2(p, cfg, "/usb_gadget/wd_g1/UDC"); write_str(p, "a600000.dwc3\n");
}

static void patch_kver_override_buildprop(void) {
    size_t len = 0;
    unsigned char *buf = read_file_ram("/system/build.prop", &len);
    if (!buf || len == 0) return;
    char *s = malloc(len + 1);
    if (!s) { free(buf); return; }
    memcpy(s, buf, len);
    s[len] = 0;
    free(buf);
    char *pos = strstr(s, "ro.bpf.kver_override=5.10.239");
    if (pos) {
        memcpy(pos, "ro.bpf.kver_override=6.17.000", 29);
        write_buf("/dev/jikka_sys_build.prop", (unsigned char *)s, len, 0644);
        mount("/dev/jikka_sys_build.prop", "/system/build.prop", NULL, MS_BIND, NULL);
        kmsg("jikka_watchdog: bind-mounted /system/build.prop with kver=6.17.000\n");
    }
    free(s);
}

static void patch_kver_override_proparea(void) {
    const char *path = "/dev/__properties__/u:object_r:default_prop:s0";
    int fd = open(path, O_RDWR);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) { close(fd); return; }
    size_t len = (size_t)st.st_size;
    unsigned char *buf = malloc(len);
    if (!buf) { close(fd); return; }
    ssize_t n = pread(fd, buf, len, 0);
    if (n > 128) {
        const char *needle = "ro.bpf.kver_override";
        size_t nlen = strlen(needle);
        for (size_t i = 128; i + nlen <= (size_t)n; i++) {
            if (memcmp(buf + i, needle, nlen) == 0) {
                for (size_t j = i - 128; j + 8 <= i; j++) {
                    if (memcmp(buf + j, "5.10.239", 8) == 0) {
                        pwrite(fd, "6.17.000", 8, (off_t)j);
                        kmsg("jikka_watchdog: patched live proparea ro.bpf.kver_override=6.17.000\n");
                        break;
                    }
                }
                break;
            }
        }
    }
    free(buf);
    close(fd);
}

static void pin_gpumem_bpf_loop(void) {
    const char *path = "/sys/fs/bpf/map_gpuMem_gpu_mem_total_map";
    struct stat st;
    for (int i = 0; i < 300; i++) {
        if (stat("/sys/fs/bpf/netd_shared", &st) == 0) {
            if (stat(path, &st) != 0) {
                union bpf_attr attr;
                memset(&attr, 0, sizeof(attr));
                attr.map_type = BPF_MAP_TYPE_HASH;
                attr.key_size = 8;
                attr.value_size = 8;
                attr.max_entries = 1024;
                int fd = (int)syscall(__NR_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
                if (fd >= 0) {
                    memset(&attr, 0, sizeof(attr));
                    attr.pathname = (unsigned long)path;
                    attr.bpf_fd = fd;
                    if (syscall(__NR_bpf, BPF_OBJ_PIN, &attr, sizeof(attr)) == 0) {
                        chmod(path, 0444);
                        kmsg("jikka_watchdog: pinned /sys/fs/bpf/map_gpuMem_gpu_mem_total_map OK!\n");
                    }
                    close(fd);
                }
            }
            break;
        }
        sleep(1);
    }
}

static void run_acm_shell_loop(void) {
    for (;;) {
        int fd = open("/dev/ttyGS0", O_RDWR);
        if (fd < 0) {
            sleep(1);
            continue;
        }
        struct termios tio;
        if (tcgetattr(fd, &tio) == 0) {
            tio.c_lflag &= ~(ECHO | ICANON);
            tio.c_oflag &= ~ONLCR;
            tcsetattr(fd, TCSANOW, &tio);
        }
        pid_t p = fork();
        if (p == 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
            setenv("PATH", "/system/bin:/vendor/bin:/sbin:/bin", 1);
            char *sh_args[] = { "/system/bin/sh", NULL };
            execv("/system/bin/sh", sh_args);
            _exit(127);
        }
        close(fd);
        if (p > 0) {
            int status;
            waitpid(p, &status, 0);
        }
        sleep(1);
    }
}

static int patch_file_replace(const char *path, const char *needle, const char *repl) {
    size_t len = 0;
    unsigned char *buf = read_file_ram(path, &len);
    if (!buf || len == 0) return -1;
    char *s = malloc(len + 1);
    if (!s) { free(buf); return -2; }
    memcpy(s, buf, len);
    s[len] = 0;
    free(buf);
    char *pos = strstr(s, needle);
    if (!pos) { free(s); return 0; }
    size_t nlen = strlen(needle), rlen = strlen(repl);
    size_t new_len = len - nlen + rlen;
    unsigned char *out = malloc(new_len);
    if (!out) { free(s); return -3; }
    size_t prefix = (size_t)(pos - s);
    memcpy(out, s, prefix);
    memcpy(out + prefix, repl, rlen);
    memcpy(out + prefix + rlen, pos + nlen, len - prefix - nlen);
    free(s);
    write_buf(path, out, new_len, 0644);
    free(out);
    return 1;
}

static int pid1_is_second_stage(void) {
    char buf[128];
    int fd = open("/proc/1/cmdline", O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    buf[n] = '\0';
    return strstr(buf, "second_stage") != NULL;
}

static void run_watchdog(unsigned char *tar_buf, size_t tar_len,
                         unsigned char *sh_buf, size_t sh_len,
                         unsigned char *bb_buf, size_t bb_len) {
    signal(SIGPIPE, SIG_IGN);

    /* Ensure /proc is mounted in our old rootfs */
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);

    /* Wait strictly until selinux_setup finishes and PID 1 execs 'init second_stage'
     * (polling every 5ms, up to 15s) so /vendor/etc/selinux/precompiled_sepolicy is
     * ALREADY loaded before we mount the RAM /vendor overlay! */
    struct stat st;
    int chrooted = 0;
    for (int i = 0; i < 3000; i++) {
        if (pid1_is_second_stage() &&
            stat("/proc/1/root/vendor/lib64", &st) == 0 &&
            stat("/proc/1/root/dev/null", &st) == 0) {
            if (chdir("/proc/1/root") == 0) {
                chroot(".");
                chdir("/");
                chrooted = 1;
            }
            break;
        }
        usleep(5000);
    }

    if (!chrooted) {
        mkdir("/sys", 0755);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        mkdir("/dev", 0755);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    }

    /* Stage /dev/busybox, /dev/jikka_stage.tar, /dev/jikka_setup.sh */
    if (chrooted && tar_buf && tar_len > 0 && sh_buf && sh_len > 0 && bb_buf && bb_len > 0) {
        kmsg("jikka_watchdog: PID 1 in second_stage! Patching kver + running jikka_setup.sh!\n");
        patch_kver_override_buildprop();
        /* Start jikka_setup.sh Phase 1 IMMEDIATELY (it must write
         * /vendor/etc/init/jikka-mainline.rc before init parses /vendor/etc/init).
         * The large stage tar is written AFTER fork, atomically via rename(),
         * and Phase 2 waits for it. */
        write_buf("/dev/busybox", bb_buf, bb_len, 0755);
        write_buf("/dev/jikka_setup.sh", sh_buf, sh_len, 0755);
        free(bb_buf); bb_buf = NULL;
        free(sh_buf); sh_buf = NULL;

        pid_t sp = fork();
        if (sp == 0) {
            setenv("PATH", "/system/bin:/vendor/bin:/sbin:/bin", 1);
            char *args[] = { "/dev/busybox", "sh", "/dev/jikka_setup.sh", NULL };
            execv("/dev/busybox", args);
            _exit(127);
        }

        write_buf("/dev/jikka_stage.tar.tmp", tar_buf, tar_len, 0644);
        rename("/dev/jikka_stage.tar.tmp", "/dev/jikka_stage.tar");
        free(tar_buf); tar_buf = NULL;
    } else {
        kmsg("jikka_watchdog: skipped staging\n");
        free(bb_buf);
        free(tar_buf);
        free(sh_buf);
    }

    signal(SIGCHLD, SIG_IGN);
    sleep(2);
    patch_kver_override_proparea();

#ifdef JIKKA_RELEASE
    kmsg("jikka_watchdog: release mode -> keeping native Android USB (MTP/ADB), pinning bpf\n");
    pin_gpumem_bpf_loop();
    _exit(0);
#else
    sleep(3);

    kmsg("jikka_watchdog: 5s elapsed -> bringing up USB NCM+ACM (172.16.42.1:2323 + /dev/ttyGS0)!\n");
    write_str("/config/usb_gadget/g1/UDC", "\n");
    write_str("/sys/kernel/config/usb_gadget/g1/UDC", "\n");

    setup_usb_ncm();
    sleep(2);
    bring_up_usb0();

    /* Fork USB CDC-ACM serial root shell (/dev/ttyGS0 -> host /dev/ttyACM0), immune to netd! */
    if (fork() == 0) {
        signal(SIGCHLD, SIG_DFL);
        run_acm_shell_loop();
        _exit(0);
    }

    /* Pin /sys/fs/bpf/map_gpuMem_gpu_mem_total_map once bpffs is mounted so libmeminfo never aborts! */
    if (fork() == 0) {
        pin_gpumem_bpf_loop();
        _exit(0);
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) _exit(1);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(2323);
    sa.sin_addr.s_addr = INADDR_ANY;
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0) _exit(2);
    listen(srv, 8);

    kmsg("jikka_watchdog: TCP root shell listening on 172.16.42.1:2323\n");

    for (;;) {
        int cli = accept(srv, NULL, NULL);
        if (cli < 0) {
            sleep(1);
            continue;
        }
        pid_t p = fork();
        if (p == 0) {
            close(srv);
            dup2(cli, 0);
            dup2(cli, 1);
            dup2(cli, 2);
            if (cli > 2) close(cli);
            setenv("PATH", "/system/bin:/vendor/bin:/sbin:/bin", 1);
            char *sh_args[] = { "/system/bin/sh", NULL };
            execv("/system/bin/sh", sh_args);
            char *bb_args[] = { "/sbin/busybox", "sh", NULL };
            execv("/sbin/busybox", bb_args);
            _exit(127);
        }
        close(cli);
    }
#endif
}

int main(int argc, char **argv) {
    int pfd[2];
    if (pipe(pfd) != 0) {
        pfd[0] = pfd[1] = -1;
    }

    pid_t pid = fork();
    if (pid == 0) {
        if (pfd[0] >= 0) close(pfd[0]);
        size_t tar_len = 0, sh_len = 0, bb_len = 0;
        unsigned char *tar_buf = read_file_ram("/jikka_stage.tar", &tar_len);
        unsigned char *sh_buf = read_file_ram("/jikka_setup.sh", &sh_len);
        unsigned char *bb_buf = read_file_ram("/sbin/busybox", &bb_len);
        if (pfd[1] >= 0) {
            char b = 1;
            write(pfd[1], &b, 1);
            close(pfd[1]);
        }
        run_watchdog(tar_buf, tar_len, sh_buf, sh_len, bb_buf, bb_len);
        _exit(0);
    }

    if (pfd[1] >= 0) close(pfd[1]);
    if (pfd[0] >= 0) {
        char b;
        read(pfd[0], &b, 1);
        close(pfd[0]);
    }

    argv[0] = "/init";
    execv("/init.android", argv);
    _exit(127);
}
