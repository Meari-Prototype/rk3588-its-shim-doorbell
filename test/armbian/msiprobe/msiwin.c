// msiwin.c：msiprobe 的子命令 msiwin（由 msiprobe.c 包含；宿主机上的测试编译见文件末尾）。
//
// msiprobe msiwin [-d <BDF>] [-l <日志>] [-L <锁的 fd>] [-t <秒>] [-k <秒>] [-f <进程号>] [-o <文件>]
//                 <地址低 32 位> <地址高 32 位> <数据 16 位> -- <命令> [参数...]
//
// 在一个进程中完成"改动 PCIe 设备的 MSI 地址与数据 → 运行触发命令让设备发中断 → 恢复原值并读回"。门铃脚本
// （run-doorbell-sw.sh、run-doorbell-mcu.sh、run-reach-sram7.sh）的每一次设备写入都经这里。三个位置参数为十六进制
// （不含 0x，最多 8、8、4 位）。测试地址须在 4 GiB 以下（地址高 32 位为 0），且不低于 0x200000，否则在改动之前中止
// （退出码 2），原因见 mw_test_bad()。
//   -d  设备，缺省 0002:21:00.0（段 2 的无线网卡，同 lab-common.sh 的 D）
//   -l  日志，以追加方式打开，缺省 /var/tmp/msiprobe-msiwin.log
//   -L  调用方持有实验锁的 fd（lab-common.sh 的 LAB_LOCK_FD）；不提供时自己取锁
//   -t  触发命令的超时，缺省 15 s；-k  超时发出 SIGTERM 之后到 SIGKILL 的宽限，缺省 5 s（各 1～600）
//   -f  监视的进程（run-doorbell-sw.sh 的 msiprobe fwd）；-o  监视的文件（fwd 的输出）。该进程退出，或文件中出现以
//       PAGE-MOVED 开头的行时，立即恢复，然后结束触发命令
//
// 输出的每一行以 "msiwin: " 开头，与调用脚本自己的行区分。
//
// 协议号（MW_PROTOCOL）：msiwin 的行为每改一次加一，包括选项、退出码、输出的行，以及改动与恢复的做法。msiprobe 无参数
// 运行时，用法的最后一行为 "msiwin protocol <协议号>"。门铃脚本（lab-session.sh 的 lab_begin）在任何改动之前核对它与
// 脚本期望的值相同，不同时 ABORT。原因：用法行相同而行为不同的 msiprobe 与脚本配用时，脚本对退出码与输出行的判定可能
// 不成立。
//
// 不变量与保证它们的代码：
//   1. 启动（cmd_msiwin() 开头，早于其余各步）：以 rt_sigprocmask 系统调用屏蔽全部可屏蔽信号（含 glibc 保留的 32、33 号），
//      直到进程退出都不解除，失败时以退出码 2 中止；fd 0～2 中关闭的以 /dev/null 补上（否则随后打开的配置空间可能得到
//      fd 1，输出被写进配置空间）；SIGPIPE 忽略，SIGCHLD 为缺省处理（继承来的 SIG_IGN 会使子进程被自动回收）。
//   2. 改动之前（mw_prepare() 与 cmd_msiwin()）：打开日志、取锁、检查测试地址、打开监视对象与配置空间、找到 MSI capability
//      （所用寄存器的末端不超过 0x100）、读原值并检查；最后再查一次待处理的结束请求，并写 "MSI WINDOW" 行。任何一步失败（含
//      结束请求已挂起、"MSI WINDOW" 行没能整行写入日志或 fsync 失败）都输出 "ABORT: ... nothing changed"，退出码 2，设备没有
//      被改动。单独运行（不提供 -L）而无法取得锁时，ABORT 行仅写标准输出，不写日志。
//   3. 输出（mw_say()、mw_out_open()）：每行先写日志，再写标准输出。写标准输出不阻塞，出错（EIO、EPIPE、EAGAIN）忽略，日志
//      仍然写入。"MSI WINDOW" 行、恢复的结论行与最后的 END 行写日志后 fsync。mw_say() 返回整行是否写入日志（sync 时含
//      fsync）。从 "MSI WINDOW" 行起，fsync 的行（"MSI WINDOW" 行与随后的 ABORT 行、恢复的结论行、END 行）没能整行写入日志
//      （例如磁盘已满）或 fsync 失败时，该行另写入内核日志（/dev/kmsg，级别 warning，行首 "msiprobe: "，mw_kmsg()）；内核
//      日志也无法写入时忽略，不影响恢复与退出码。
//   4. 改动（mw_set()）：关 MSI → 写地址与数据 → 读回核对 → 再检查一次监视条件与待处理的信号 → 写控制字使能并读回；任一步
//      不符或条件成立时不再往下做，直接恢复，不运行触发命令。
//   5. 触发（mw_trigger()、mw_child()）：fork 之前再检查一次待处理的信号。子进程把信号处置恢复为缺省、清空屏蔽字后 exec，
//      exec 失败时经设置了 O_CLOEXEC 的管道传回 errno；子进程留在本进程的进程组中，发给进程组的 Ctrl-C 结束触发命令。父进程
//      以 sigtimedwait 等 SIGCHLD，每 10 ms 醒来检查监视条件、待处理的信号与超时；其中之一成立时立即恢复，然后发 SIGTERM
//      （另发 SIGCONT），宽限之后发 SIGKILL，并回收子进程；SIGKILL 之后 1 s 仍未退出时不再等。
//   6. 恢复（mw_restore_once()，仅执行一次）：以原控制字去掉使能位关 MSI 并读回确认，无法关闭时重试。确认关闭之后写回原地址
//      与数据 → 读回 → 写回原控制字 → 读回；全部相符输出 "MSI restored ..."，否则输出 "RESTORE-MISMATCH: ..."。仍无法关闭时
//      输出 "RESTORE-MISMATCH: MSI not disabled ..."：原值是内核正在使用的 MSI（控制字含使能位、地址为 ITS 转换页）时写回
//      原数据与原地址（先数据后地址），回到内核自己的设置；否则地址寄存器保持现状（测试地址已写入时即保留测试地址），见
//      mw_restore()。测试地址在 4 GiB 以下，写回过程中地址仅可能是测试地址或原地址。
//   7. 退出码（MW_EXIT_*）：2 改动之前中止；3 恢复不符；0、1、4、5、6、7 都是 MSI 已恢复，另行区分触发命令的结局。有改动的
//      运行以 "END exit <退出码>: ..." 一行结束，该行注明 MSI 是否已恢复。
// 待处理的信号：本进程屏蔽了全部信号，发给它的信号一直挂起，不会递送。其中 SIGINT、SIGTERM、SIGHUP、SIGQUIT 表示要求结束
// （mw_stop_pending()）：改动之前查到时 ABORT（退出码 2）；使能之前、fork 之前与等待触发命令期间查到时不使能、不启动触发
// 命令或提前结束它，退出码 1；触发命令自行结束时若已挂起（例如触发命令自己处理了 Ctrl-C 的 SIGINT、正常退出），同样按被
// 信号结束处理，退出码 1。写 END 行之前再查一次：回收触发命令之后、或超时之后的宽限期内到达的结束请求使退出码 0、4 改为 1
// （恢复不符时仍为 3）。信号即使被继承为 SIG_IGN，屏蔽期间同样挂起（内核不丢弃被屏蔽的信号）。其余信号不处理。
// 剩余风险：
// - SIGKILL 与 SIGSTOP 不能屏蔽。本进程在 "MSI WINDOW" 行之后、恢复的结论行之前被 SIGKILL，或此间断电、内核崩溃时，设备
//   可能仍指向测试地址（日志中有 "MSI WINDOW" 行而没有其后的结论行）；被 SIGSTOP 时设备保持测试设置，直到 SIGCONT。
//   cgroup freezer（例如 systemd 冻结单元）冻结本进程时与 SIGSTOP 相同，直到解冻。
// - 程序故障（SIGSEGV 等）由内核强制递送，屏蔽无法阻止。
// - 监视条件成立时（fwd 已退出，或报告 PAGE-MOVED：迁移完成时旧页已归还内核），测试地址所在的页可能已被内核重新分配。从条件
//   发生到 MSI 关闭之间设备的写入仍落在该页上，这是主要的暴露窗口。窗口长度为检测延迟加上恢复的配置访问：fwd 退出时本进程
//   每 10 ms 检查一次；迁移时另加 fwd 核对物理页的间隔（约 20 ms）。
// - posted 写：PCIe 中无需完成报文的写请求，发出方不等待其到达目标。设备在关 MSI 的配置写完成之前已发出的 MSI 写入是
//   posted 写，可能在 MSI 关闭之后才到达，同样可能落到测试地址。run-doorbell-sw.sh 正常结束时 msiprobe fwd 在本进程退出
//   之后才释放该页，这些写入落在仍被持有的页上，无害。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434   // 各架构相同（Linux 5.3 起）
#endif

#define MW_BDF_DEFAULT "0002:21:00.0"
#define MW_LOG_DEFAULT "/var/tmp/msiprobe-msiwin.log"
#define MW_LOCK_PATH   "/run/lock/msiprobe-lab.lock"   // 与 lab-common.sh 的 LAB_LOCK 相同
#define MW_POLL_MS     10                              // 等待触发命令时检查监视条件、信号与超时的间隔
#define MW_OFF_TRIES   5                               // 恢复时关 MSI 的尝试次数
#define MW_ITS0_TRANSLATER 0xFE650040u                 // ITS0 的 GITS_TRANSLATER（Linux 为该网卡设置的 MSI 地址）
#define MW_ITS1_TRANSLATER 0xFE670040u                 // ITS1 的 GITS_TRANSLATER
#define MW_TEST_MIN    0x200000u                       // 测试地址的下限（mw_test_bad()）
#define MW_PROTOCOL    1                               // 协议号（见文件开头），与 lab-session.sh 的 LAB_MSIWIN_PROTOCOL 同时修改

enum {
    MW_EXIT_DONE = 0,       // MSI 已恢复；触发命令自行结束（其退出码见 TRIGGER 行）
    MW_EXIT_SIGNALED = 1,   // MSI 已恢复；触发命令被外来信号结束（例如终端的 Ctrl-C），或本进程收到 INT、TERM、HUP、QUIT
                            // （触发命令没有启动、被提前结束，自行结束时结束请求已挂起，或结束之前查到结束请求）
    MW_EXIT_ABORT = 2,      // 改动之前中止（含测试地址不合要求、改动之前已挂起的结束请求、"MSI WINDOW" 行无法写入日志），
                            // 设备没有被改动
    MW_EXIT_MISMATCH = 3,   // 恢复的读回不符（RESTORE-MISMATCH），须重启
    MW_EXIT_TIMEOUT = 4,    // MSI 已恢复；触发命令超时，被本程序结束
    MW_EXIT_WATCH = 5,      // MSI 已恢复；-f 的进程退出或 -o 的文件出现 PAGE-MOVED，触发命令没有运行或被本程序提前结束
    MW_EXIT_NOTSET = 6,     // MSI 已恢复；测试值没能写入，或触发命令没能启动（fork 或 exec 失败），触发命令没有运行
    MW_EXIT_LOST = 7,       // MSI 已恢复；waitpid 出错，触发命令的结局不明
};

enum { MW_T_EXITED, MW_T_SIGNALED, MW_T_TIMEOUT, MW_T_WATCH, MW_T_NOTRUN, MW_T_LOST };

static int mw_log = -1;        // 日志
static int mw_out = -1;        // 标准输出（或其非阻塞的单独打开）；-1 时不写
static int mw_out_sock;        // 标准输出是 socket：以 MSG_DONTWAIT 发送
static int mw_cfg = -1;        // 配置空间
static int mw_lfd = -1;        // 本进程打开的锁文件（OFD 锁；不提供 -L 时也持 flock），持有到进程退出
static int mw_pidfd = -1;      // -f 的进程
static pid_t mw_fpid;
static int mw_ofd = -1;        // -o 的文件
static const char *mw_opath;
static int mw_om;              // -o：行首 "PAGE-MOVED" 已匹配的字符数；-1 表示当前不在行首
static pid_t mw_unreaped;      // SIGKILL 之后没能回收的子进程

struct mw_msi { unsigned cap, ctl, lo, hi, data; int is64; };   // 寄存器偏移；hi 仅 is64 时存在
struct mw_val { uint32_t ctl, lo, hi, data; };

static const struct mw_msi *mw_rm;   // 恢复用：MSI 寄存器与原值（mw_restore_once()）
static const struct mw_val *mw_ro;
static int mw_rst = -1;              // 恢复的结果：-1 尚未恢复，1 全部相符，0 不符
static int mw_tw;                    // 已向地址与数据寄存器发出测试值的写入（mw_set()；无法关闭 MSI 时的报告用）
static int mw_log_errno;             // 最近一次写日志或 fsync 失败的 errno（mw_say()）
static const char *mw_logpath;       // 日志的路径（内核日志中的说明用）
static int mw_kmsg_on;               // 即将写 "MSI WINDOW" 行：此后无法写入日志的 fsync 行另写内核日志（mw_say()）

#ifdef MSIWIN_TEST
static unsigned long mw_t_delay;      // MSIWIN_TEST_DELAY_US
static unsigned long mw_t_nwr;        // 已执行的配置空间写入次数
static unsigned long mw_t_nrd;        // 已执行的配置空间读取次数
static const char *mw_t_drop;         // MSIWIN_TEST_DROP_WRITE
static const char *mw_t_ones;         // MSIWIN_TEST_ONES_READ
static long mw_t_dead = -1;           // MSIWIN_TEST_DEAD_AFTER_WRITE
static void mw_test_init(void)
{
    const char *d = getenv("MSIWIN_TEST_DELAY_US");
    mw_t_delay = d ? strtoul(d, NULL, 10) : 0;
    mw_t_drop = getenv("MSIWIN_TEST_DROP_WRITE");
    mw_t_ones = getenv("MSIWIN_TEST_ONES_READ");
    d = getenv("MSIWIN_TEST_DEAD_AFTER_WRITE");
    mw_t_dead = d ? strtol(d, NULL, 10) : -1;
}
static int mw_t_listed(const char *list, unsigned long n)
{
    for (const char *p = list; p && *p; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
        if (strtoul(p, NULL, 10) == n) return 1;
    return 0;
}
#endif

// 写满 n 字节返回 0；写入出错或无法写入（例如超出 RLIMIT_FSIZE、磁盘已满）返回 -1，errno 为原因
static int mw_write_all(int fd, const char *b, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return -1;
        if (w == 0) {
            errno = EIO;
            return -1;
        }
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

// 内核日志（/dev/kmsg，级别 warning）：一行没能写入日志时的另一处记录，同 msiprobe fwd 的 WARNING 行。b 为整行（含行尾换行），
// 写入时附上日志路径与写日志失败的原因。打开或写入失败时忽略。
// 当一次写入超过内核的记录上限时，内核拒绝整条写入。记录上限随内核版本与配置：6.7 起为 1024 字节；6.7 之前为 992 字节，
// CONFIG_PRINTK_CALLER=y 时约 976 字节 [推断]。这些取值未对照内核源码核实。因此，一条记录（含 "<4>" 与行尾换行）截断到
// 959 字节，低于上述各上限。
// 限制：/proc/sys/kernel/printk_devkmsg 为 off 时，内核不接受用户经 /dev/kmsg 写入的记录，本函数的记录不出现在内核日志中
// [推断]。
// 测试编译写 $MSIWIN_TEST_KMSG（不设时不写）。
static void mw_kmsg(const char *b, size_t n)
{
#ifdef MSIWIN_TEST
    const char *kp = getenv("MSIWIN_TEST_KMSG");
    if (!kp) return;
    int fd = open(kp, O_WRONLY | O_APPEND | O_CREAT | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, 0644);
#else
    int fd = open("/dev/kmsg", O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
#endif
    if (fd < 0) return;
    char k[960];
    int len = snprintf(k, sizeof k, "<4>msiprobe: not written to the log %.200s (%s): %.*s", mw_logpath ? mw_logpath : "?",
                       strerror(mw_log_errno), (int)(n > 0 ? n - 1 : 0), b);
    if (len > 0) {
        size_t m = (size_t)len < sizeof k - 1 ? (size_t)len : sizeof k - 2;
        k[m++] = '\n';
        ssize_t w = write(fd, k, m);
        (void)w;
    }
    close(fd);
}

// 一行输出（行首加 "msiwin: "）：先写日志（sync 为 1 时随后 fsync），再写标准输出。标准输出无法写入时忽略，结论在日志中。
// 返回 0 表示整行写入日志（sync 为 1 时 fsync 也成功）；日志没有打开、没能整行写入或 fsync 失败时返回 -1（errno 记入
// mw_log_errno），标准输出仍然写入。从 "MSI WINDOW" 行起（mw_kmsg_on），sync 为 1 的行（"MSI WINDOW" 行与随后的 ABORT 行、
// 恢复的结论行、END 行）没能写入日志时，另写内核日志。
// vsnprintf 出错时不一定设置 errno。因此，调用之前把 errno 清零，出错而 errno 仍为 0 时记为 EINVAL。
static int mw_say(int sync, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int mw_say(int sync, const char *fmt, ...)
{
    static const char pfx[] = "msiwin: ";
    char b[1024];
    va_list ap;
    int ok = -1;
    memcpy(b, pfx, sizeof pfx - 1);
    va_start(ap, fmt);
    errno = 0;
    int n = vsnprintf(b + sizeof pfx - 1, sizeof b - sizeof pfx, fmt, ap);
    va_end(ap);
    if (n < 0) {
        mw_log_errno = errno ? errno : EINVAL;
        return -1;
    }
    n += (int)sizeof pfx - 1;
    if ((size_t)n > sizeof b - 2) n = (int)sizeof b - 2;
    b[n++] = '\n';
    if (mw_log >= 0) {
        if (mw_write_all(mw_log, b, (size_t)n) == 0 && (!sync || fsync(mw_log) == 0)) ok = 0;
        else mw_log_errno = errno;
    } else {
        mw_log_errno = EBADF;
    }
    if (ok != 0 && sync && mw_kmsg_on) mw_kmsg(b, (size_t)n);
    if (mw_out >= 0) {
        ssize_t w = mw_out_sock ? send(mw_out, b, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL) : write(mw_out, b, (size_t)n);
        (void)w;
    }
    return ok;
}

// fd 0～2 中关闭的以 /dev/null 补上。否则随后打开的日志、配置空间可能得到 fd 1，写标准输出的行会写进配置空间。
// 返回 -1 表示无法补上（无法打开 /dev/null）。
static int mw_std_fds(void)
{
    for (int fd = 0; fd <= 2; fd++) {
        if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) continue;
        int n = open("/dev/null", O_RDWR | O_NOCTTY);   // 得到最小的空闲 fd，即 fd（更小的已打开或已补上）
        if (n != fd) {
            if (n >= 0) close(n);
            return -1;
        }
    }
    return 0;
}

// 标准输出：普通文件直接写（不会因终端或管道阻塞，且与调用方共用文件偏移）；socket 以 MSG_DONTWAIT 发送；终端、管道等
// 经 /proc/self/fd/1 另行打开并置 O_NONBLOCK（新的打开文件描述，不改变调用方共用的那个）。终端被 Ctrl-S 暂停或管道读端
// 不读时写入返回 EAGAIN，读端已退出时返回 EPIPE，终端已挂断时返回 EIO 或无法打开；这些情形下的输出仅在日志中。
static void mw_out_open(void)
{
    struct stat st;
    if (fstat(1, &st) != 0) return;
    if (S_ISREG(st.st_mode)) {
        mw_out = 1;
    } else if (S_ISSOCK(st.st_mode)) {
        mw_out = 1;
        mw_out_sock = 1;
    } else {
        mw_out = open("/proc/self/fd/1", O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    }
}

// ABORT 行（改动之前中止），返回 MW_EXIT_ABORT。原因格式化失败时，缓冲区的内容不确定，改为输出固定的说明。
static int mw_abort(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int mw_abort(const char *fmt, ...)
{
    char b[600] = "";
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n < 0) snprintf(b, sizeof b, "(the reason could not be formatted)");
    (void)mw_say(1, "ABORT: %s; nothing changed (msiwin pid %d)", b, (int)getpid());
    return MW_EXIT_ABORT;
}

static const char *mw_signame(int s)
{
    const char *n = sigabbrev_np(s);
    return n ? n : "?";
}

// 待处理的结束请求：SIGINT、SIGTERM、SIGHUP、SIGQUIT 之一挂起时返回其信号号，否则返回 0
static int mw_stop_pending(void)
{
    static const int stop[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT };
    sigset_t p;
    if (sigpending(&p) != 0) return 0;
    for (size_t i = 0; i < sizeof stop / sizeof stop[0]; i++)
        if (sigismember(&p, stop[i]) == 1) return stop[i];
    return 0;
}

// 配置空间按小端字节序读写 1、2、4 字节（sysfs 的 config 文件对对齐的 2、4 字节访问按字、双字访问设备）。
// 设备不响应时，sysfs 的读取不返回错误而得到全 1，写入同样不返回错误 [推断]。依据：内核的 pci_read_config 不检查
// pci_user_read_config_* 的返回值，后者出错时得到全 1；未对照 drivers/pci 的源码核实。因此各处读回都与期望值比对，并单独
// 识别全 1。
static int mw_cfg_rd(unsigned off, unsigned len, uint32_t *v)
{
    unsigned char b[4] = { 0 };
#ifdef MSIWIN_TEST
    if (mw_t_delay) usleep(mw_t_delay);
    ++mw_t_nrd;
    if ((mw_t_dead >= 0 && (long)mw_t_nwr >= mw_t_dead) || mw_t_listed(mw_t_ones, mw_t_nrd)) {
        *v = len == 4 ? 0xffffffffu : len == 2 ? 0xffffu : 0xffu;
        return 0;
    }
#endif
    if (pread(mw_cfg, b, len, off) != (ssize_t)len) return -1;
    *v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return 0;
}

static int mw_cfg_wr(unsigned off, unsigned len, uint32_t v)
{
    unsigned char b[4] = { (unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16), (unsigned char)(v >> 24) };
#ifdef MSIWIN_TEST
    if (mw_t_delay) usleep(mw_t_delay);
    ++mw_t_nwr;
    if (mw_t_listed(mw_t_drop, mw_t_nwr) || (mw_t_dead >= 0 && (long)mw_t_nwr > mw_t_dead)) return 0;
#endif
    return pwrite(mw_cfg, b, len, off) == (ssize_t)len ? 0 : -1;
}

// 沿 capability 链表找 MSI（ID 05）。最多经过 48 项（防止链表成环）；读到 ID ff（全 1，设备不响应）时停止。所用寄存器
// （控制字、地址、数据）的末端须不超过 0x100（标准配置空间的末尾），否则拒绝。返回 NULL 表示找到，否则返回原因。
static const char *mw_find_msi(struct mw_msi *m)
{
    static char why[80];
    uint32_t v, h;
    if (mw_cfg_rd(0x00, 2, &v)) return "config space unreadable";
    if (v == 0xffff) return "device not responding (vendor ID reads all-ones)";
    if (mw_cfg_rd(0x06, 2, &v)) return "config space unreadable";
    if (v == 0xffff) return "device not responding (status reads all-ones)";
    if (!(v & 0x10)) return "no capability list";
    if (mw_cfg_rd(0x34, 1, &v)) return "config space unreadable";
    for (unsigned p = v & 0xfc, n = 0; p >= 0x40 && n < 48; p = (h >> 8) & 0xfc, n++) {
        if (mw_cfg_rd(p, 2, &h)) return "config space unreadable";
        if ((h & 0xff) == 0xff) return "device not responding (capability ID reads all-ones)";
        if ((h & 0xff) != 0x05) continue;
        if (mw_cfg_rd(p + 2, 2, &v)) return "config space unreadable";
        if (v == 0xffff) return "device not responding (MSI control reads all-ones)";
        int is64 = (v >> 7) & 1;
        if (p + (is64 ? 14u : 10u) > 0x100) {
            snprintf(why, sizeof why, "MSI capability at 0x%02x (%s) extends beyond 0x100", p, is64 ? "64-bit" : "32-bit");
            return why;
        }
        m->cap = p;
        m->ctl = p + 2;
        m->lo = p + 4;
        m->is64 = is64;
        m->hi = is64 ? p + 8 : 0;
        m->data = is64 ? p + 12 : p + 8;
        return NULL;
    }
    return "no MSI capability";
}

static int mw_read(const struct mw_msi *m, struct mw_val *v)
{
    v->hi = 0;
    if (mw_cfg_rd(m->ctl, 2, &v->ctl) || mw_cfg_rd(m->lo, 4, &v->lo) || (m->is64 && mw_cfg_rd(m->hi, 4, &v->hi)) ||
        mw_cfg_rd(m->data, 2, &v->data))
        return -1;
    return 0;
}

// 写地址与数据：各项都写，任一项失败时返回 -1
static int mw_write_ad(const struct mw_msi *m, const struct mw_val *v)
{
    int bad = mw_cfg_wr(m->lo, 4, v->lo);
    if (m->is64) bad |= mw_cfg_wr(m->hi, 4, v->hi);
    bad |= mw_cfg_wr(m->data, 2, v->data);
    return bad ? -1 : 0;
}

static int mw_same_ad(const struct mw_val *a, const struct mw_val *b)
{
    return a->lo == b->lo && a->hi == b->hi && a->data == b->data;
}

// 原值的合理性检查，拦截范围与 lab-common.sh 中的检查相同（各值出自哪个脚本见该处注释）。上一次实验被强制结束、没有恢复
// 时，设备仍指向测试地址，或地址是 ITS 转换页而数据是测试值；把它误作原值恢复时，设备会继续写测试地址。地址仅接受 Linux 为
// 该网卡设置的 ITS0 转换页 0xFE650040、ITS1 的转换页 0xFE670040 与 0（驱动从未使能 MSI）；数据拒绝 5a5a、3c3c、beef、005a
// 与门铃 INTID 段 01c0～01ff。在转换页上使用数据 0000 的残留（run-taddr*.sh）与 Linux 的原值无法区分，无法检出。
// 控制字或数据读到全 1 时同样拒绝：设备不响应时 sysfs 的读取不返回错误而得到全 1，把它误作原值写回会写坏寄存器（全 1 的地址
// 已由地址检查拒绝）。地址 0 而控制字的使能位为 1 时同样拒绝：驱动从未使能 MSI 时使能位为 0，这种组合不是内核的设置，
// 而把它写回会使设备写物理地址 0。
static const char *mw_orig_bad(const struct mw_val *o)
{
    if (o->ctl == 0xffff || o->data == 0xffff) return "device not responding (all-ones)";
    if (o->hi != 0 || (o->lo != MW_ITS0_TRANSLATER && o->lo != MW_ITS1_TRANSLATER && o->lo != 0))
        return "address is not the kernel's";
    if ((o->ctl & 1) && o->lo == 0) return "MSI enabled with address 0";
    if (o->data == 0x5a5a || o->data == 0x3c3c || o->data == 0xbeef || o->data == 0x005a ||
        (o->data >= 0x01c0 && o->data <= 0x01ff))
        return "data is a test value";
    return NULL;
}

// 测试地址的检查（改动之前）。返回 NULL 表示可用，否则返回原因。
// - 地址高 32 位须为 0（4 GiB 以下）。无法关闭 MSI 而原值是内核正在使用的 MSI 时，mw_restore() 在 MSI 可能开启的状态下依次
//   写回数据、地址高、地址低。测试地址的高 32 位不为 0 时，写回地址高之后、写回地址低之前，地址为"0:测试地址低 32 位"，既
//   不是测试地址也不是原地址；写回地址低的写入丢失时，设备停在该地址（测试地址低 32 位为 0 时即物理地址 0）。高 32 位为 0
//   时写回地址高不改变地址，写回过程中地址仅可能是测试地址或原地址。门铃脚本的测试地址都在 4 GiB 以下。
// - 地址不低于 0x200000（与 run-doorbell-sw.sh 对门铃字地址的下限相同）：低地址是固件与 BL31 的内存；地址为 0 时设备写物理
//   地址 0。
static const char *mw_test_bad(const struct mw_val *t)
{
    if (t->hi != 0) return "the test address must be below 4 GiB (ADDR_HI must be 0)";
    if (t->lo < MW_TEST_MIN) return "the test address must not be below 0x200000 (firmware and BL31 memory, or address 0)";
    return NULL;
}

// 原值是内核正在使用的 MSI：控制字含使能位，地址为 ITS 转换页（通过了 mw_orig_bad() 的检查，数据也已检查）。无法关闭 MSI 时
// 仅这种原值可以在 MSI 开启的状态下写回（mw_restore()）。地址 0 不视为内核的设置：MSI 开启而地址为 0 时设备写物理地址 0。
static int mw_kernel_on(const struct mw_val *o)
{
    return (o->ctl & 1) && o->hi == 0 && (o->lo == MW_ITS0_TRANSLATER || o->lo == MW_ITS1_TRANSLATER);
}

// -o 的文件：读入新增的内容，返回 1 表示出现以 PAGE-MOVED 开头的行，-1 表示读出错，0 表示没有
static int mw_scan_o(void)
{
    static const char key[] = "PAGE-MOVED";
    char b[4096];
    for (;;) {
        ssize_t n = read(mw_ofd, b, sizeof b);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == EAGAIN ? 0 : -1;
        if (n == 0) return 0;
        for (ssize_t i = 0; i < n; i++) {
            if (mw_om >= 0) {
                if (b[i] == key[mw_om]) {
                    if (++mw_om == (int)sizeof key - 1) {
                        mw_om = -1;   // 该行其余部分不再匹配
                        return 1;
                    }
                    continue;
                }
                mw_om = -1;
            }
            if (b[i] == '\n') mw_om = 0;
        }
    }
}

// 监视条件：返回原因，或 NULL。poll 出错或读文件出错时，监视对象的状态无法确认。因此，这两种出错同样视为条件成立，提前
// 恢复 MSI。
static const char *mw_watch_hit(void)
{
    static char why[320];
    if (mw_pidfd >= 0) {
        struct pollfd p = { .fd = mw_pidfd, .events = POLLIN };
        if (poll(&p, 1, 0) != 0) {
            snprintf(why, sizeof why, "watched process %d exited", (int)mw_fpid);
            return why;
        }
    }
    if (mw_ofd >= 0) {
        int r = mw_scan_o();
        if (r) {
            snprintf(why, sizeof why, r > 0 ? "PAGE-MOVED in %s" : "cannot read %s", mw_opath);
            return why;
        }
    }
    return NULL;
}

// 改动：关 MSI → 写地址与数据 → 读回核对 → 再检查一次监视条件与待处理的信号 → 写控制字使能并读回。返回 NULL 表示测试值
// 已生效；否则返回没有完成的一步或成立的条件，*stop 为相应的 MW_T_*（读回不符为 MW_T_NOTRUN）。关 MSI 写入的是原控制字
// 去掉使能位，不用读回值（读到全 1 时会写出保留位）。
static const char *mw_set(const struct mw_msi *m, const struct mw_val *o, const struct mw_val *t, int *stop)
{
    static char why[360];
    struct mw_val r;
    uint32_t off = o->ctl & ~1u, on = o->ctl | 1u;
    *stop = MW_T_NOTRUN;
    if (mw_cfg_wr(m->ctl, 2, off) || mw_cfg_rd(m->ctl, 2, &r.ctl) || r.ctl != off) return "disabling MSI";
    mw_tw = 1;
    if (mw_write_ad(m, t) || mw_read(m, &r) || !mw_same_ad(&r, t) || r.ctl != off) return "address/data readback";
    // 使能之前再检查一次：-f 的进程可能刚刚退出，结束请求可能在改动期间到达
    const char *w = mw_watch_hit();
    if (w) {
        *stop = MW_T_WATCH;
        snprintf(why, sizeof why, "watch condition before enabling MSI: %s", w);
        return why;
    }
    int s = mw_stop_pending();
    if (s) {
        *stop = MW_T_SIGNALED;
        snprintf(why, sizeof why, "%s pending before enabling MSI", mw_signame(s));
        return why;
    }
    if (mw_cfg_wr(m->ctl, 2, on) || mw_cfg_rd(m->ctl, 2, &r.ctl) || r.ctl != on) return "enabling MSI";
    return NULL;
}

// 恢复之后的 MSI 状态（RESTORE-MISMATCH 行用）
static const char *mw_msi_state(void)
{
    uint32_t c;
    if (mw_cfg_rd(mw_rm->ctl, 2, &c)) return "MSI state unknown (control register unreadable)";
    if (c == 0xffff) return "device not responding (all-ones), MSI state unknown";
    return (c & 1) ? "MSI enabled" : "MSI left disabled";
}

static void mw_now(char *b, size_t n, int rd, const struct mw_val *r)
{
    if (rd) snprintf(b, n, "addr=%08x:%08x data=%04x ctl=%04x", r->hi, r->lo, r->data, r->ctl);
    else snprintf(b, n, "config space unreadable");
}

// 恢复，结论行写日志并 fsync 后再写标准输出。返回 1 表示全部相符。
// 1. 关 MSI：写原控制字去掉使能位，读回确认使能位为 0（读取失败或读到全 1 都不视为确认），不成功时重试，最多 MW_OFF_TRIES 次。
// 2. 仍无法关闭（MSI 可能仍开启），报告 RESTORE-MISMATCH，按原值分两种情形：
//    - 原值是内核正在使用的 MSI（mw_kernel_on()）：写回原数据，再写回原地址，回到内核自己的设置。先写数据：两次写入之间
//      设备若写入，写的是测试地址（实验的目标），而不是以测试数据写 ITS 转换页。测试地址与原地址的高 32 位都为 0
//      （mw_test_bad()、mw_orig_bad()），写回地址高不改变地址。写回的写入丢失时，终态如下：
//      - 数据的写回丢失、地址低的写回成功：测试数据已写入时，终态为"MSI 开启、ITS 转换页、测试数据"，设备以测试数据为
//        EventID 写转换页。ITT（中断转换表）：ITS 为每个设备保存的表，把 EventID（MSI 的数据）映射到 INTID。当 EventID
//        超出该设备的 ITT 范围或没有映射时，这次写入不产生 LPI（GIC 架构规范 IHI0069G 的 GITS_TRANSLATER：此类写入被
//        忽略）。GITS_FCTLR.UEE 为 1 时，ITS 另把这类转换错误记入 RAS 错误记录（GIC-600 TRM 表 3-3）。测试数据（门铃
//        INTID、5a5a、3c3c）超出 Linux 为该网卡分配的 ITT 范围 [推断]。
//      - 地址低的写回丢失：测试地址已写入时，设备停在测试地址；测试地址没有写入时（mw_set() 第一步关 MSI 就失败），地址
//        寄存器仍为原地址。
//    - 其余原值（例如"地址 0、MSI 未使能"）：地址寄存器保持现状，不写回。MSI 开启时写回原地址，设备随即写原地址；原地址
//      为 0 时设备写物理地址 0（RK3588 的 DRAM 从 0 开始）。测试地址已写入时设备继续写测试地址。
//    报告注明各读值的来源（最后一次关 MSI 的读回、关 MSI 之后读回的寄存器、写回之后读回的寄存器、最后读回的控制字）与测试
//    地址的写入是否已发出（mw_set() 第一步关 MSI 就失败时从未发出）。写回之后不能确认 MSI 已关闭，报告写明
//    "without MSI confirmed disabled"。
//    剩余风险：设备继续写测试地址时，调用脚本按退出码 3 不做依赖 MSI 已恢复的清理（run-doorbell-sw.sh 的 fwd 继续持有该页）；
//    但监视条件成立（fwd 已退出）时该页可能已归还内核，设备的写入可能落进内核重新分配的内存，须立即重启。
// 3. 确认关闭之后写回原地址与数据并读回；不符时不写原控制字（写回原控制字会以错误的地址或数据重新打开 MSI），MSI 保持关闭。
// 4. 写回原控制字并读回全部寄存器。原控制字本身含使能位（Linux 正在使用 MSI）时，MSI 在这一步以原地址重新打开。
static int mw_restore(const struct mw_msi *m, const struct mw_val *o)
{
    struct mw_val r;
    uint32_t off = o->ctl & ~1u, c = 0;
    char now[80], after[80];
    int rdc = -1, tries;
    for (tries = 1; tries <= MW_OFF_TRIES; tries++) {
        (void)mw_cfg_wr(m->ctl, 2, off);
        rdc = mw_cfg_rd(m->ctl, 2, &c);
        if (rdc == 0 && c != 0xffff && !(c & 1)) break;
        if (tries < MW_OFF_TRIES) {
            struct timespec ts = { 0, 1000000L };
            nanosleep(&ts, NULL);
        }
    }
    if (tries > MW_OFF_TRIES) {
        char last[100];
        if (rdc) snprintf(last, sizeof last, "last disable readback failed: MSI state unknown");
        else if (c == 0xffff)
            snprintf(last, sizeof last, "last disable readback ctl=ffff: device not responding (all-ones), MSI state unknown");
        else snprintf(last, sizeof last, "last disable readback ctl=%04x: MSI STILL ENABLED", (unsigned)c);
        mw_now(now, sizeof now, mw_read(m, &r) == 0, &r);
        const char *tw = mw_tw ? "write had been issued" : "write was never issued";
        if (mw_kernel_on(o)) {
            (void)mw_cfg_wr(m->data, 2, o->data);
            if (m->is64) (void)mw_cfg_wr(m->hi, 4, o->hi);
            (void)mw_cfg_wr(m->lo, 4, o->lo);
            int rd = mw_read(m, &r) == 0;
            mw_now(after, sizeof after, rd, &r);
            int back = rd && r.ctl == o->ctl && mw_same_ad(&r, o);
            (void)mw_say(1, "RESTORE-MISMATCH: MSI not disabled after %d attempts (%s; registers read after the attempts: "
                         "%s; the test address %s); the original MSI was enabled at the kernel's address, so the original "
                         "data and then the address were written back without MSI confirmed disabled: registers read "
                         "after the write-back: %s, %s; final control readback: %s; sync, then reboot the board "
                         "(msiwin pid %d)", MW_OFF_TRIES, last, now, tw, after,
                         back ? "back at the kernel's own setting" : "NOT the original setting", mw_msi_state(),
                         (int)getpid());
            return 0;
        }
        (void)mw_say(1, "RESTORE-MISMATCH: MSI not disabled after %d attempts; address registers left as they are (the "
                     "test address %s): %s; registers read after the attempts: %s; original addr=%08x:%08x data=%04x "
                     "ctl=%04x not written back; sync, then reboot the board (msiwin pid %d)", MW_OFF_TRIES, tw, last, now,
                     o->hi, o->lo, o->data, o->ctl, (int)getpid());
        return 0;
    }
    (void)mw_write_ad(m, o);
    int rd = mw_read(m, &r) == 0;
    if (rd && r.ctl == off && mw_same_ad(&r, o)) {
        (void)mw_cfg_wr(m->ctl, 2, o->ctl);
        rd = mw_read(m, &r) == 0;
        if (rd && r.ctl == o->ctl && mw_same_ad(&r, o)) {
            (void)mw_say(1, "MSI restored addr=%08x:%08x data=%04x ctl=%04x (msiwin pid %d)", r.hi, r.lo, r.data, r.ctl,
                         (int)getpid());
            return 1;
        }
    }
    mw_now(now, sizeof now, rd, &r);
    (void)mw_say(1, "RESTORE-MISMATCH: %s, expected addr=%08x:%08x data=%04x ctl=%04x; %s; sync, then reboot the board "
                 "(msiwin pid %d)", now, o->hi, o->lo, o->data, o->ctl, mw_msi_state(), (int)getpid());
    return 0;
}

// 恢复仅执行一次：监视条件、结束请求或超时成立时在结束触发命令之前执行，否则在触发命令结束之后执行
static int mw_restore_once(void)
{
    if (mw_rst < 0) mw_rst = mw_restore(mw_rm, mw_ro);
    return mw_rst;
}

static long mw_ms(const struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)(t.tv_sec - t0->tv_sec) * 1000L + (t.tv_nsec - t0->tv_nsec) / 1000000L;
}

// 触发命令的子进程：信号处置恢复为缺省（含继承来的 SIG_IGN，否则调用方忽略的 SIGINT 也会被触发命令忽略，Ctrl-C 无法结束
// 扫描），标准输入、输出与错误接 /dev/null（触发命令不读写终端，不会因 SIGTTIN、SIGTTOU 或 Ctrl-S 停止或阻塞），关闭继承的锁
// fd，最后清空屏蔽字并 exec。exec 失败时把 errno 写进管道 efd（设置了 O_CLOEXEC，exec 成功时随之关闭）。不调用 setpgid，
// 留在本进程的进程组中。
// 信号处置与屏蔽字用 rt_sigaction、rt_sigprocmask 系统调用：glibc 的 sigaction 拒绝它保留的 32、33 号。内核的
// struct sigaction 在 aarch64 与 x86_64 上都是 处理函数、标志、sa_restorer、64 位信号集（两者都定义 SA_RESTORER）。
static void mw_child(char **cmd, int lockfd, int efd) __attribute__((noreturn));
static void mw_child(char **cmd, int lockfd, int efd)
{
    struct { void (*handler)(int); unsigned long flags; void (*restorer)(void); uint64_t mask; } ksa = { SIG_DFL, 0, NULL, 0 };
    for (long s = 1; s <= 64; s++) syscall(SYS_rt_sigaction, s, &ksa, NULL, sizeof ksa.mask);   // SIGKILL、SIGSTOP 返回错误，忽略
    int fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) close(fd);
    }
    if (lockfd > 2) close(lockfd);
    uint64_t none = 0;
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &none, NULL, sizeof none);
    execvp(cmd[0], cmd);
    int e = errno;
    ssize_t w = write(efd, &e, sizeof e);
    (void)w;
    _exit(127);
}

// 运行触发命令并等它结束。返回 MW_T_*。
static int mw_trigger(char **cmd, int lockfd, long tmo_ms, long grace_ms)
{
    struct timespec t0;
    int ep[2];
    int s = mw_stop_pending();
    if (s) {
        (void)mw_say(0, "TRIGGER not started: %s pending", mw_signame(s));
        return MW_T_SIGNALED;
    }
    if (pipe2(ep, O_CLOEXEC | O_NONBLOCK) != 0) {
        (void)mw_say(0, "TRIGGER not started: pipe: %s", strerror(errno));
        return MW_T_NOTRUN;
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(ep[0]);
        close(ep[1]);
        (void)mw_say(0, "TRIGGER not started: fork: %s", strerror(e));
        return MW_T_NOTRUN;
    }
    if (pid == 0) mw_child(cmd, lockfd, ep[1]);
    close(ep[1]);
    sigset_t chld;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    int why = 0, st = 0, reaped = 0, lost = 0;
    long term_at = 0, kill_at = -1;
    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            reaped = 1;
            break;
        }
        if (r < 0 && errno != EINTR) {
            (void)mw_say(0, "TRIGGER lost: waitpid: %s; its outcome is unknown", strerror(errno));
            lost = 1;
            break;
        }
        long el = mw_ms(&t0);
        if (!why) {
            char reason[340] = "";
            const char *w = mw_watch_hit();
            int sig = w ? 0 : mw_stop_pending();
            if (w) {
                why = MW_T_WATCH;
                snprintf(reason, sizeof reason, "%s", w);
            } else if (sig) {
                why = MW_T_SIGNALED;
                snprintf(reason, sizeof reason, "%s pending", mw_signame(sig));
            } else if (el >= tmo_ms) {
                why = MW_T_TIMEOUT;
                snprintf(reason, sizeof reason, "timeout (%ld s)", tmo_ms / 1000);
            }
            if (why) {
                // 先恢复，再结束触发命令：触发命令可能要几秒才退出（直到 SIGKILL），其间设备不能再指向测试地址
                (void)mw_say(0, "TRIGGER stopped after %ld ms: %s; restoring the MSI first", el, reason);
                (void)mw_restore_once();
                // 另发 SIGCONT：被 Ctrl-Z 停止的触发命令也能处理 SIGTERM
                kill(pid, SIGTERM);
                kill(pid, SIGCONT);
                term_at = mw_ms(&t0);
                (void)mw_say(0, "TRIGGER SIGTERM sent after %ld ms", term_at);
            }
        } else if (kill_at < 0) {
            if (el - term_at >= grace_ms) {
                kill(pid, SIGKILL);
                kill_at = el;
                (void)mw_say(0, "TRIGGER still running %ld s after SIGTERM; SIGKILL sent", grace_ms / 1000);
            }
        } else if (el - kill_at >= 1000) {
            (void)mw_say(0, "TRIGGER not reaped 1 s after SIGKILL; not waiting any longer");
            break;
        }
        struct timespec ts = { 0, MW_POLL_MS * 1000000L };
        sigtimedwait(&chld, NULL, &ts);
    }
    int e = 0;
    ssize_t n = read(ep[0], &e, sizeof e);   // exec 失败时子进程写入的 errno；exec 成功或子进程尚未退出时没有数据
    close(ep[0]);
    int execfail = reaped && n == (ssize_t)sizeof e;
    long el = mw_ms(&t0);
    // 触发命令自行退出时，结束请求可能已挂起：Ctrl-C 的 SIGINT 同时发给本进程与触发命令，触发命令自己处理 SIGINT 并正常退出
    // 时，循环先回收到它，没有查挂起的信号。这种情形按被信号结束处理（调用脚本据此不再继续下一步）。
    int pend = !why && reaped && !execfail && WIFEXITED(st) ? mw_stop_pending() : 0;
    if (lost) {
        // 不是本进程的子进程（ECHILD），没有可回收的
    } else if (!reaped) {
        mw_unreaped = pid;
    } else if (execfail) {
        (void)mw_say(0, "TRIGGER not started: exec %s: %s", cmd[0], strerror(e));
    } else if (WIFSIGNALED(st)) {
        (void)mw_say(0, "TRIGGER killed by signal %d (%s) after %ld ms", WTERMSIG(st), mw_signame(WTERMSIG(st)), el);
    } else {
        (void)mw_say(0, "TRIGGER exit %d after %ld ms", WEXITSTATUS(st), el);
    }
    if (why) return why;
    if (lost) return MW_T_LOST;
    if (execfail) return MW_T_NOTRUN;
    if (pend) {
        (void)mw_say(0, "TRIGGER exited while %s was pending (stop request): treated as ended by a signal", mw_signame(pend));
        return MW_T_SIGNALED;
    }
    return reaped && WIFSIGNALED(st) ? MW_T_SIGNALED : MW_T_EXITED;
}

static int mw_hexarg(const char *s, size_t maxdigits, uint32_t *v)
{
    size_t n = strlen(s);
    uint32_t x = 0;
    if (n == 0 || n > maxdigits) return -1;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        x = x << 4 | (uint32_t)d;
    }
    *v = x;
    return 0;
}

static int mw_decarg(const char *s, long lo, long hi, long *v)
{
    char *e;
    errno = 0;
    long x = strtol(s, &e, 10);
    if (errno || e == s || *e || x < lo || x > hi) return -1;
    *v = x;
    return 0;
}

// BDF 仅接受 dddd:bb:dd.f（小写十六进制），不让参数改变 sysfs 路径的其余部分
static int mw_bdf_ok(const char *s)
{
    if (strlen(s) != 12 || s[4] != ':' || s[7] != ':' || s[10] != '.') return 0;
    for (int i = 0; i < 12; i++)
        if (i != 4 && i != 7 && i != 10 && !((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

struct mw_args {
    const char *bdf, *log, *opath;
    int lockfd;          // -L；-1 表示自己取锁
    long tmo, grace;     // 毫秒
    pid_t fpid;
    struct mw_val t;     // 测试值（ctl 不用）
    char **cmd;
};

static int mw_usage(void)
{
    return mw_abort("usage: msiprobe msiwin [-d BDF] [-l LOG] [-L LOCKFD] [-t SECS] [-k SECS] [-f PID] [-o FILE] "
                    "ADDR_LO ADDR_HI DATA -- COMMAND [ARG...] (hex; the test address must be below 4 GiB, ADDR_HI 0, and "
                    "not below 0x200000)");
}

static int mw_parse(int argc, char **argv, struct mw_args *a)
{
    long v;
    int i = 0;
    a->bdf = MW_BDF_DEFAULT;
    a->log = MW_LOG_DEFAULT;
    a->opath = NULL;
    a->lockfd = -1;
    a->tmo = 15000;
    a->grace = 5000;
    a->fpid = 0;
    for (; i < argc && argv[i][0] == '-' && strcmp(argv[i], "--") != 0; i += 2) {
        const char *o = argv[i], *s = i + 1 < argc ? argv[i + 1] : NULL;
        if (!s || strlen(o) != 2) return -1;
        switch (o[1]) {
        case 'd': if (!mw_bdf_ok(s)) return -1; a->bdf = s; break;
        case 'l': a->log = s; break;
        case 'L': if (mw_decarg(s, 3, 65535, &v)) return -1; a->lockfd = (int)v; break;
        case 't': if (mw_decarg(s, 1, 600, &v)) return -1; a->tmo = v * 1000; break;
        case 'k': if (mw_decarg(s, 1, 600, &v)) return -1; a->grace = v * 1000; break;
        case 'f': if (mw_decarg(s, 2, 0x3fffffff, &v)) return -1; a->fpid = (pid_t)v; break;
        case 'o': a->opath = s; break;
        default: return -1;
        }
    }
    if (argc - i < 5 || strcmp(argv[i + 3], "--") != 0) return -1;
    if (mw_hexarg(argv[i], 8, &a->t.lo) || mw_hexarg(argv[i + 1], 8, &a->t.hi) || mw_hexarg(argv[i + 2], 4, &a->t.data))
        return -1;
    a->t.ctl = 0;
    a->cmd = argv + i + 4;
    return 0;
}

static const char *mw_lock_path(void)
{
#ifdef MSIWIN_TEST
    const char *p = getenv("MSIWIN_TEST_LOCK");
    if (p) return p;
#endif
    return MW_LOCK_PATH;
}

// 实验锁。本进程总是自己打开锁文件（O_NOFOLLOW，须为普通文件），fd 不关闭，持有到进程退出（设置了 O_CLOEXEC，触发命令
// 不继承）。-L：该 fd 须与锁文件是同一个文件，在其打开文件描述上以 flock 再取一次（调用方已持有时不冲突；未持有而别人持有时
// 失败），确认处于调用方的锁内。不提供 -L：在自己打开的 fd 上以 flock 取锁。
// 另在自己打开的 fd 上取 OFD 锁（fcntl F_OFD_SETLK，与 flock 互不影响）：同一打开文件描述上的 flock 不互斥，持同一 -L 的两个
// msiwin 靠它互斥。
static int mw_take_lock(const struct mw_args *a)
{
    struct stat st, ls;
    const char *lp = mw_lock_path();
    mw_lfd = open(lp, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | (a->lockfd < 0 ? O_CREAT : 0), 0644);
    if (mw_lfd < 0) return mw_abort("cannot open lab lock %s: %s", lp, strerror(errno));
    if (fstat(mw_lfd, &st) != 0 || !S_ISREG(st.st_mode)) return mw_abort("lab lock %s is not a regular file", lp);
    if (a->lockfd >= 0) {
        if (fstat(a->lockfd, &ls) != 0 || st.st_dev != ls.st_dev || st.st_ino != ls.st_ino)
            return mw_abort("fd %d is not the lab lock %s", a->lockfd, lp);
        if (flock(a->lockfd, LOCK_EX | LOCK_NB) != 0)
            return mw_abort("lab lock %s (fd %d) not held: %s", lp, a->lockfd, strerror(errno));
    } else if (flock(mw_lfd, LOCK_EX | LOCK_NB) != 0) {
        return mw_abort("another experiment holds the lab lock %s (%s; a leftover msiprobe fwd? see fuser -v %s)", lp,
                        strerror(errno), lp);
    }
    struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0, .l_pid = 0 };
    if (fcntl(mw_lfd, F_OFD_SETLK, &fl) != 0)
        return mw_abort("another msiwin holds the lab lock %s (%s)", lp, strerror(errno));
    return -1;
}

// 改动之前的各步，失败时返回 MW_EXIT_ABORT（已输出 ABORT 行），成功返回 -1
static int mw_prepare(struct mw_args *a, struct mw_msi *m, struct mw_val *o)
{
    struct stat st;
    char path[300];

    // 日志：拒绝符号链接；O_NONBLOCK 使 FIFO 在没有读者时无法打开，而不是阻塞；仅接受普通文件
    mw_logpath = a->log;
    mw_log = open(a->log, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC, 0644);
    if (mw_log < 0) return mw_abort("cannot open log %s: %s", a->log, strerror(errno));
    if (fstat(mw_log, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(mw_log);
        mw_log = -1;
        return mw_abort("log %s is not a regular file", a->log);
    }

    // 单独运行（不提供 -L）时，日志可能属于正持有实验锁的另一份运行；被拒绝的一份写入这份日志，会打乱持锁者在其中的记录。
    // 因此，取锁失败的 ABORT 行仅写标准输出。提供 -L 时，调用方持有锁，日志属于调用方，ABORT 行仍写入日志。
    int lf = mw_log;
    if (a->lockfd < 0) mw_log = -1;
    int r = mw_take_lock(a);
    mw_log = lf;
    if (r >= 0) return r;
    // 测试地址在取锁之后检查：ABORT 行写入调用方的日志时，仅持锁者写这份日志
    const char *tb = mw_test_bad(&a->t);
    if (tb) return mw_abort("test addr=%08x:%08x: %s", a->t.hi, a->t.lo, tb);

    if (a->fpid) {
        mw_fpid = a->fpid;
        mw_pidfd = (int)syscall(SYS_pidfd_open, a->fpid, 0);   // pidfd_open 返回的 fd 设置了 close-on-exec
        if (mw_pidfd < 0) return mw_abort("cannot watch process %d: %s", (int)a->fpid, strerror(errno));
        if (mw_watch_hit()) return mw_abort("watched process %d has already exited", (int)a->fpid);
    }
    if (a->opath) {
        mw_opath = a->opath;
        mw_ofd = open(a->opath, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        if (mw_ofd < 0) return mw_abort("cannot open %s: %s", a->opath, strerror(errno));
        if (fstat(mw_ofd, &st) != 0 || !S_ISREG(st.st_mode)) return mw_abort("%s is not a regular file", a->opath);
        r = mw_scan_o();
        if (r) return mw_abort(r > 0 ? "%s already has a PAGE-MOVED line" : "cannot read %s", a->opath);
    }

#ifdef MSIWIN_TEST
    const char *cp = getenv("MSIWIN_TEST_CONFIG");
    if (!cp) return mw_abort("MSIWIN_TEST_CONFIG not set (test build)");
    snprintf(path, sizeof path, "%s", cp);
#else
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/config", a->bdf);
#endif
    mw_cfg = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (mw_cfg < 0) return mw_abort("cannot open %s: %s", path, strerror(errno));
    const char *bad = mw_find_msi(m);
    if (bad) return mw_abort("%s: %s", path, bad);
    if (mw_read(m, o)) return mw_abort("cannot read the MSI registers of %s", a->bdf);
    bad = mw_orig_bad(o);
    if (bad)
        return mw_abort("saved MSI addr=%08x:%08x data=%04x ctl=%04x: %s (left over by a killed test?); sync, then reboot "
                        "the board", o->hi, o->lo, o->data, o->ctl, bad);
    return -1;
}

static const char *mw_exit_meaning(int rc)
{
    switch (rc) {
    case MW_EXIT_DONE: return "trigger ended by itself";
    case MW_EXIT_SIGNALED: return "stop request (INT/TERM/HUP/QUIT) or trigger ended by a signal";
    case MW_EXIT_TIMEOUT: return "trigger timed out";
    case MW_EXIT_WATCH: return "watch condition, trigger stopped early or not run";
    case MW_EXIT_NOTSET: return "test MSI not set or trigger not started";
    case MW_EXIT_LOST: return "trigger lost, outcome unknown";
    default: return "RESTORE-MISMATCH";
    }
}

static int cmd_msiwin(int argc, char **argv)
{
    // 屏蔽全部信号（内核不让屏蔽 SIGKILL、SIGSTOP，自动去掉这两个）。不用 sigprocmask：glibc 不屏蔽它内部使用的 32、33 号
    // 信号，而单线程的本程序没有为它们安装处理函数，缺省动作是结束进程。内核的信号集为 64 位。
    uint64_t all = ~(uint64_t)0;
    long blk = syscall(SYS_rt_sigprocmask, SIG_BLOCK, &all, NULL, sizeof all);
    int blk_errno = errno;
    if (mw_std_fds() != 0) return MW_EXIT_ABORT;   // fd 0～2 无法补上：无处可写，什么都不做
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    mw_out_open();
    if (blk != 0) return mw_abort("rt_sigprocmask: %s (signals not blocked)", strerror(blk_errno));
#ifdef MSIWIN_TEST
    mw_test_init();
#endif

    struct mw_args a;
    struct mw_msi m;
    struct mw_val o;
    if (mw_parse(argc, argv, &a)) return mw_usage();
    int r = mw_prepare(&a, &m, &o);
    if (r >= 0) return r;
    mw_rm = &m;
    mw_ro = &o;

    char when[32] = "", cmdline[200] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm)) strftime(when, sizeof when, "%F %T", &tm);
    for (char **c = a.cmd; *c; c++) {
        size_t n = strlen(cmdline);
        snprintf(cmdline + n, sizeof cmdline - n, " %s", *c);
    }
    // 改动之前已挂起的结束请求（例如 Ctrl-C 在启动期间到达）：什么都不改
    int s = mw_stop_pending();
    if (s) return mw_abort("%s pending (stop request) before any change", mw_signame(s));
    // 改动之前的最后一行：其后没有恢复的结论行时，本进程在窗口中被 SIGKILL，或断电、内核崩溃。这一行没能整行写入日志或
    // fsync 失败时不改动：日志中可能留下半行或整行而没有 END 行，按判读规则视为可能没有恢复（保守）；ABORT 行仍写标准输出。
    // 从这一行起，无法写入日志的 fsync 行另写内核日志：这一行无法写入时，它与随后的 ABORT 行（日志同样无法写入时）都在内核
    // 日志中，ABORT 行说明设备没有被改动。此前的 ABORT 行不写内核日志：日志中没有这次运行的 "MSI WINDOW" 行，判读不涉及它。
    mw_kmsg_on = 1;
    if (mw_say(1, "MSI WINDOW pid %d %s: device %s msi-cap 0x%02x%s orig addr=%08x:%08x data=%04x ctl=%04x; "
               "test addr=%08x:%08x data=%04x; trigger:%s", (int)getpid(), when, a.bdf, m.cap, m.is64 ? "" : " (32-bit)",
               o.hi, o.lo, o.data, o.ctl, a.t.hi, a.t.lo, a.t.data, cmdline) != 0)
        return mw_abort("cannot write the MSI WINDOW line to the log %s: %s", a.log, strerror(mw_log_errno));

    int trig;
    const char *bad = mw_set(&m, &o, &a.t, &trig);
    if (bad) {
        (void)mw_say(0, "MSI not enabled: %s; trigger not run", bad);
    } else {
        (void)mw_say(0, "MSI set addr=%08x:%08x data=%04x ctl=%04x", a.t.hi, a.t.lo, a.t.data, o.ctl | 1u);
        trig = mw_trigger(a.cmd, a.lockfd, a.tmo, a.grace);
    }
    int ok = mw_restore_once();
    if (mw_unreaped > 0 && waitpid(mw_unreaped, NULL, WNOHANG) != mw_unreaped)
        (void)mw_say(0, "TRIGGER pid %d still not reaped; left to init", (int)mw_unreaped);
    int rc;
    switch (trig) {
    case MW_T_SIGNALED: rc = MW_EXIT_SIGNALED; break;
    case MW_T_TIMEOUT: rc = MW_EXIT_TIMEOUT; break;
    case MW_T_WATCH: rc = MW_EXIT_WATCH; break;
    case MW_T_NOTRUN: rc = MW_EXIT_NOTSET; break;
    case MW_T_LOST: rc = MW_EXIT_LOST; break;
    default: rc = MW_EXIT_DONE; break;
    }
    // 回收触发命令之后（mw_trigger() 仅在回收之后查一次）或超时之后的宽限期内（不查）到达的结束请求：调用脚本按退出码 1
    // 不再继续下一步，因此退出码 0、4 改为 1。恢复不符时退出码 3 优先，不改。
    int late = ok && (rc == MW_EXIT_DONE || rc == MW_EXIT_TIMEOUT) ? mw_stop_pending() : 0;
    if (late) {
        (void)mw_say(0, "%s pending at the end (stop request after the last check): exit %d reported as exit %d",
                     mw_signame(late), rc, MW_EXIT_SIGNALED);
        rc = MW_EXIT_SIGNALED;
    }
    if (!ok) rc = MW_EXIT_MISMATCH;
    (void)mw_say(1, "END exit %d: %s; %s (msiwin pid %d)", rc, mw_exit_meaning(rc),
                 ok ? "MSI restored" : "MSI NOT RESTORED, see RESTORE-MISMATCH; sync, then reboot the board", (int)getpid());
    return rc;
}

#ifdef MSIWIN_TEST
// 宿主机上的测试编译（不含 msiprobe 的其余子命令）：gcc -O2 -Wall -Wextra -DMSIWIN_TEST -o msiwin-test msiwin.c
// 配置空间改为文件 $MSIWIN_TEST_CONFIG，锁改为 $MSIWIN_TEST_LOCK；$MSIWIN_TEST_DELAY_US 使每次配置空间访问前等待（扩大信号
// 到达的时间窗口）；$MSIWIN_TEST_DROP_WRITE（逗号分隔的序号，从 1 起）使对应的配置空间写入不执行而报告成功（模拟写入丢失）；
// $MSIWIN_TEST_ONES_READ（逗号分隔的读取序号，从 1 起）使对应的读取得到全 1；$MSIWIN_TEST_DEAD_AFTER_WRITE=N 模拟设备在第
// N 次写入之后不再响应：此后的读取都得到全 1，写入都不执行（N 为 0 时从一开始）；$MSIWIN_TEST_KMSG 代替 /dev/kmsg（不设时
// 不写内核日志）。
// 发行编译（msiprobe.c 包含本文件，不定义 MSIWIN_TEST）不含这些钩子与本函数。
int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "msiwin") == 0) return cmd_msiwin(argc - 2, argv + 2);
    fprintf(stderr, "usage: msiwin-test msiwin ...\n");
    return 2;
}
#endif
