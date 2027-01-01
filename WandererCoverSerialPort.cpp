/* *******************************************************************************
 * MIT License
 *
 * Copyright (c) 2025-2026 Nico Trost
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 * **************************************************************************** */

#include "WandererCoverSerialPort.h"
#include "WandererCoverLogging.h"
#ifdef _WIN32
#include <windows.h>
#include <string>
#else
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <poll.h>
#include <climits>
#include <cstdlib>
#include <string>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <libudev.h>
#endif
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <memory>
#include <thread>
#include <algorithm>

namespace WandererCover
{
#ifdef _WIN32
    static std::string ToDevicePath(const char *portName)
    {
        // Accept either "COM3" or "\\.\\COM3" style input
        std::string s(portName);
        if (s.rfind("\\\\.", 0) == 0)
            return s;
        if (s.rfind("COM", 0) == 0 && s.size() > 3)
        {
            // COM10+ require \\.\\ prefix
            return std::string("\\\\.\\") + s;
        }
        if (s.rfind("COM", 0) == 0)
            return s;
        return s; // fallback
    }
#endif

#ifndef _WIN32
    /* True if the tty belongs to a CH340 USB-serial chip (1a86:7523), the one
     * the cover uses */
    bool IsCh340(struct udev_device *tty)
    {
        struct udev_device *parent = udev_device_get_parent_with_subsystem_devtype(
            tty, "usb", "usb_device");
        if (!parent)
        {
            return false;
        }

        const char *vid = udev_device_get_sysattr_value(parent, "idVendor");
        const char *pid = udev_device_get_sysattr_value(parent, "idProduct");
        return vid && pid && strcmp(vid, "1a86") == 0 && strcmp(pid, "7523") == 0;
    }

    static bool IsCh340Device(const struct stat &info)
    {
        if (!S_ISCHR(info.st_mode))
            return false;

        std::unique_ptr<struct udev, decltype(&udev_unref)> udev(udev_new(), &udev_unref);
        if (!udev)
            return false;

        std::unique_ptr<struct udev_device, decltype(&udev_device_unref)> tty(
            udev_device_new_from_devnum(udev.get(), 'c', info.st_rdev), &udev_device_unref);
        return tty && IsCh340(tty.get());
    }

    bool IsCh340Port(const char *path)
    {
        struct stat info{};
        return stat(path, &info) == 0 && IsCh340Device(info);
    }

    /* Path of the in-use marker for a port: /tmp/ch34x-<port name>.lock, named
     * after the real device node so a symlink (/dev/serial/by-id/...) maps to
     * the same marker */
    static std::string InUseMarkerPath(const char *portName)
    {
        char resolved[PATH_MAX];
        const char *path = realpath(portName, resolved) ? resolved : portName;
        const char *name = strrchr(path, '/');
        return std::string("/tmp/ch34x-") + (name ? name + 1 : path) + ".lock";
    }

    /* Open a marker file. /tmp is writable by everyone: accept regular files
     * only, open() of e.g. a named pipe would wait forever. */
    static int OpenInUseMarker(const std::string &path, int extraFlags = 0)
    {
        int lockFd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | extraFlags, 0644);
        struct stat st;
        if (lockFd >= 0 && (fstat(lockFd, &st) != 0 || !S_ISREG(st.st_mode)))
        {
            close(lockFd);
            lockFd = -1;
            errno = EINVAL;
        }
        return lockFd;
    }

    /* True if another process holds the port's in-use marker, i.e. the port is
     * open for use rather than just being probed by a scan */
    static bool IsMarkedInUse(const char *portName)
    {
        int lockFd = OpenInUseMarker(InUseMarkerPath(portName));
        if (lockFd < 0)
        {
            return false;
        }
        bool held = flock(lockFd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
        close(lockFd);
        return held;
    }

    /* A scan holds a port for 1.5 to 3.5 s, that of some SDKs (LensControl
     * before 1.1.0, Gemini, OCAL) for 5.5 s. If a busy port is not released for
     * this long, it is in use. */
    static const int kMaxProbeHoldMs = 7000;

    /* Reports when a program releases a port, i.e. closes a writable descriptor
     * of it. Neither a refused open() nor PortLockTest counts as a release. */
    class PortWatch
    {
    public:
        explicit PortWatch(const char *portName)
        {
            struct stat st;
            if (stat(portName, &st) != 0)
            {
                return;
            }
            device = st.st_dev;
            inode = st.st_ino;
            fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            if (fd >= 0 && inotify_add_watch(fd, portName, IN_CLOSE_WRITE) < 0)
            {
                close(fd);
                fd = -1;
            }
        }
        ~PortWatch()
        {
            if (fd >= 0)
                close(fd);
        }
        PortWatch(const PortWatch &) = delete;
        PortWatch &operator=(const PortWatch &) = delete;

        /* False if the watch could not be set up (no inotify instance free, no
         * permission yet), or if the name leads to another device by now, as a
         * /dev/serial/by-path link does after replugging */
        bool IsWatching(const char *portName) const
        {
            struct stat st;
            return fd >= 0 && stat(portName, &st) == 0 && st.st_dev == device && st.st_ino == inode;
        }

        /* True if the port was released since the last call */
        bool WasReleased()
        {
            char events[1024];
            bool released = false;
            while (fd >= 0 && read(fd, events, sizeof(events)) > 0)
            {
                released = true;
            }
            return released;
        }

    private:
        int fd = -1;
        dev_t device = 0;
        ino_t inode = 0;
    };

    /* Tests the lock (flock) another program holds on a port that can be
     * opened. Uses a read-only descriptor for it: opening and closing the port
     * for writing would look like a release to other waiting scans. */
    class PortLockTest
    {
    public:
        PortLockTest() {}
        ~PortLockTest() { Stop(); }
        PortLockTest(const PortLockTest &) = delete;
        PortLockTest &operator=(const PortLockTest &) = delete;

        /* True if the port is locked. If it is not, or can't be opened, open()
         * and flock() tell what is the matter. The descriptor is kept until
         * Stop(): closing it before the port is opened could reset the device. */
        bool IsLocked(const char *portName)
        {
            if (fd >= 0 && !IsCurrent(portName))
            {
                Stop();
            }
            if (fd < 0)
            {
                fd = open(portName, O_RDONLY | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
            }
            if (fd < 0)
            {
                return false;
            }
            if (flock(fd, LOCK_EX | LOCK_NB) != 0)
            {
                return errno == EWOULDBLOCK;
            }
            flock(fd, LOCK_UN);
            return false;
        }

        void Stop()
        {
            if (fd >= 0)
                close(fd);
            fd = -1;
        }

    private:
        /* False if the device is gone, or the name leads to another one by now */
        bool IsCurrent(const char *portName) const
        {
            struct stat named, opened;
            struct pollfd pfd = {fd, 0, 0};
            return stat(portName, &named) == 0 && fstat(fd, &opened) == 0 &&
                   named.st_dev == opened.st_dev && named.st_ino == opened.st_ino &&
                   poll(&pfd, 1, 0) == 0;
        }

        int fd = -1;
    };
#endif

    bool SerialPort::Open(const char *portName)
    {
        WC_DEBUG("SerialPort::Open: Attempting to open %s", portName);

        /* Never leak a previously opened descriptor */
        Close();
#ifdef _WIN32
        std::string device = ToDevicePath(portName);

        HANDLE h = CreateFileA(device.c_str(),
                               GENERIC_READ | GENERIC_WRITE,
                               0,
                               NULL,
                               OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL,
                               NULL);
        if (h == INVALID_HANDLE_VALUE)
        {
            WC_ERROR("SerialPort::Open: Failed to open port %s (errno=%lu)", device.c_str(), GetLastError());
            return false;
        }

        DCB dcb = {0};
        dcb.DCBlength = sizeof(DCB);
        if (!GetCommState(h, &dcb))
        {
            WC_ERROR("SerialPort::Open: GetCommState failed (err=%lu)", GetLastError());
            CloseHandle(h);
            return false;
        }

        // Configure 115200 8N1 NOFLOW
        dcb.BaudRate = CBR_115200;
        dcb.ByteSize = 8;
        dcb.Parity = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        dcb.fDtrControl = DTR_CONTROL_DISABLE;
        dcb.fRtsControl = RTS_CONTROL_DISABLE;
        dcb.fOutxCtsFlow = FALSE;
        dcb.fOutxDsrFlow = FALSE;
        dcb.fDsrSensitivity = FALSE;
        dcb.fNull = FALSE;
        dcb.fBinary = TRUE;
        dcb.fAbortOnError = FALSE;

        if (!SetCommState(h, &dcb))
        {
            WC_ERROR("SerialPort::Open: SetCommState failed (err=%lu)", GetLastError());
            CloseHandle(h);
            return false;
        }

        COMMTIMEOUTS timeouts = {0};
        timeouts.ReadIntervalTimeout = 50;
        timeouts.ReadTotalTimeoutMultiplier = 0;
        timeouts.ReadTotalTimeoutConstant = 0;
        timeouts.WriteTotalTimeoutMultiplier = 0;
        timeouts.WriteTotalTimeoutConstant = 5000;
        SetCommTimeouts(h, &timeouts);

        /* Save handle in fd variable (support 64-bit handles on Win64) */
        fd = (intptr_t)h;

        WC_DEBUG("SerialPort::Open: Opened %s (handle=%p)", device.c_str(), h);
#else
        /* The socket may have been reused since the last scan. */
        if (!IsCh340Port(portName))
            return false;

        /* Try to open with polling retry logic for busy ports.
         * There is no kernel mechanism to wait for TIOCEXCL release, so we
         * poll at a short fixed interval until the port becomes available or
         * we exceed the total timeout budget. With several SDKs scanning at
         * once the port is probed by one after the other, which can take long:
         * keep waiting as long as it changes hands, but give up early if one
         * program just keeps it.
         *
         * O_NONBLOCK: without it, open() waits for carrier detect forever if a
         * previous user left CLOCAL cleared on the tty. It is removed again once
         * the port is configured. */
        int open_fd = -1;
        int attempt = 0;
        int totalWaitMs = 0;
        int lastReleaseMs = 0; /* When the port was last released by anyone, as far as known */
        PortLockTest lockTest;
        std::unique_ptr<PortWatch> watch; /* Only for a busy port: a user has few inotify instances (often 128) */
        const int totalTimeoutMs = retryDelayMs * maxRetries; /* Total timeout budget in ms */
        const int pollIntervalMs = 50; /* Poll every 50ms */
        const auto start = std::chrono::steady_clock::now();

        while (open_fd < 0 && totalWaitMs < totalTimeoutMs)
        {
            if (lockTest.IsLocked(portName))
            {
                errno = EBUSY;
            }
            else
            {
                open_fd = open(portName, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
                WC_DEBUG("SerialPort::Open: Attempt %d, open() returned fd=%d, elapsed=%dms",
                         attempt + 1, open_fd, totalWaitMs);

                /* Also honour advisory locks, as taken e.g. by pyserial's
                 * exclusive mode, so a port in use by another program is treated
                 * as busy rather than probed. */
                if (open_fd >= 0 && flock(open_fd, LOCK_EX | LOCK_NB) != 0)
                {
                    int lockErrno = errno;
                    close(open_fd);
                    open_fd = -1;
                    errno = lockErrno == EWOULDBLOCK ? EBUSY : lockErrno;
                }

                /* Not needed any more, or not to be kept: a port stays exclusive
                 * after a crash of its user for as long as anyone has it open */
                int openErrno = errno;
                lockTest.Stop();
                errno = openErrno;
            }

            if (open_fd < 0)
            {
                int last_errno = errno;
                /* EACCES is usually permanent (user not in the "dialout" group), but
                 * right after the device is plugged in udev may not have applied its
                 * permissions yet, so give it a short grace period only. */
                const int permissionGraceMs = 1000;
                if (last_errno == EACCES && totalWaitMs >= permissionGraceMs)
                {
                    WC_ERROR("SerialPort::Open: Permission denied opening %s - "
                             "is the user in the 'dialout' group?", portName);
                    return false;
                }

                /* A busy port that is open for use will not become free soon -
                 * only wait for ports that are busy because they are being probed */
                if (last_errno == EBUSY && IsMarkedInUse(portName))
                {
                    WC_DEBUG("SerialPort::Open: %s is in use by another program, skipping", portName);
                    return false;
                }

                /* EBUSY: port held exclusively by another process (TIOCEXCL)
                 * EAGAIN/EACCES: temporarily unavailable - worth waiting for */
                if (last_errno == EBUSY || last_errno == EAGAIN || last_errno == EACCES)
                {
                    WC_DEBUG("SerialPort::Open: Port busy (errno=%d), polling in %dms (elapsed=%dms, timeout=%dms)...",
                            last_errno, pollIntervalMs, totalWaitMs, totalTimeoutMs);
                    if (!watch || !watch->IsWatching(portName))
                    {
                        /* Without a working watch this happens in every round:
                         * releases go unnoticed then, so wait the full time */
                        watch.reset(new PortWatch(portName));
                        lastReleaseMs = totalWaitMs;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(pollIntervalMs));
                    totalWaitMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - start).count();
                    if (watch->WasReleased())
                    {
                        lastReleaseMs = totalWaitMs;
                    }
                    else if (last_errno == EBUSY && totalWaitMs - lastReleaseMs >= kMaxProbeHoldMs)
                    {
                        WC_DEBUG("SerialPort::Open: %s was not released for %dms, in use by another program",
                                 portName, totalWaitMs - lastReleaseMs);
                        return false;
                    }
                    attempt++;
                }
                else
                {
                    WC_ERROR("SerialPort::Open: Failed to open port %s (errno=%d, unrecoverable)",
                             portName, last_errno);
                    return false;
                }
            }
        }

        if (open_fd < 0)
        {
            WC_ERROR("SerialPort::Open: Failed to open port %s after waiting %dms (timeout=%dms)",
                     portName, totalWaitMs, totalTimeoutMs);
            return false;
        }

        /* A by-path link may have changed while we waited. Check the
         * actual descriptor before changing the tty settings or writing. */
        struct stat info{};
        if (fstat(open_fd, &info) != 0 || !IsCh340Device(info))
        {
            close(open_fd);
            return false;
        }

        fd = (intptr_t)open_fd;

        /* Mark port exclusive: prevents any further open() on this device node
         * (even from the same process) until the fd is closed. This stops
         * sibling SDK scan threads from racing and consuming serial data that
         * belongs to this device's listener thread. */
        if (ioctl(open_fd, TIOCEXCL) < 0)
        {
            WC_DEBUG("SerialPort::Open: TIOCEXCL failed (errno=%d), continuing anyway", errno);
        }

        struct termios tty;
        if (tcgetattr(open_fd, &tty) != 0)
        {
            WC_ERROR("SerialPort::Open: tcgetattr failed (errno=%d)", errno);
            ioctl(open_fd, TIOCNXCL);
            close(open_fd);
            fd = -1;
            return false;
        }
        originalSettings = tty;
        haveOriginalSettings = true;

        /* Set 19200 baud rate */
        cfsetispeed(&tty, B19200);
        cfsetospeed(&tty, B19200);

        /* Control Mode Flags (c_cflag) */
        tty.c_cflag &= ~(CSIZE | CSTOPB | PARENB | PARODD | HUPCL | CRTSCTS);
        /* Clear: 
         *   CSIZE    - Character size mask
         *   CSTOPB   - Two stop bits (we want one)
         *   PARENB   - Parity enable (we want no parity)
         *   PARODD   - Odd parity (we want even/none)
         *   HUPCL    - Hang up on last close
         *   CRTSCTS  - RTS/CTS flow control (we don't need it)
         */

        tty.c_cflag |= (CLOCAL | CREAD);
        /* Set:
         *   CLOCAL   - Ignore modem control lines, local connection
         *   CREAD    - Enable receiving characters
         */

        tty.c_cflag |= CS8;     /* 8 bit data width */
        tty.c_cc[VMIN] = 0;     /* Minimum characters to read (non-blocking) */
        tty.c_cc[VTIME] = 0;    /* Read timeout in deciseconds (0 = none, we use select()) */

        /* Input Mode Flags (c_iflag) - Process incoming data */
        tty.c_iflag &= ~(PARMRK | ISTRIP | IGNCR | ICRNL | INLCR | IXOFF | IXON | IXANY);
        /* Clear:
         *   PARMRK   - Mark parity errors with special sequence
         *   ISTRIP   - Strip input to 7 bits
         *   IGNCR    - Ignore carriage return
         *   ICRNL    - Map CR to NL on input
         *   INLCR    - Map NL to CR on input
         *   IXOFF    - Enable software flow control (input)
         *   IXON     - Enable software flow control (output)
         *   IXANY    - Allow any character to restart output
         */

        tty.c_iflag |= INPCK | IGNPAR | IGNBRK;
        /* Set:
         *   INPCK    - Enable parity checking
         *   IGNPAR   - Ignore characters with parity errors
         *   IGNBRK   - Ignore break characters
         */

        /* Output Mode Flags (c_oflag) - Process outgoing data */
        tty.c_oflag &= ~(OPOST | ONLCR);
        /* Clear:
         *   OPOST    - Enable post-processing of output
         *   ONLCR    - Map NL to CR-NL on output
         * This makes output raw, no character translation
         */

        /* Local Mode Flags (c_lflag) - Control terminal behavior */
        tty.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG | IEXTEN | TOSTOP);
        /* Clear:
         *   ICANON   - Canonical (line-buffered) input mode
         *   ECHO     - Echo input characters
         *   ECHOE    - Echo erase characters
         *   ISIG     - Enable signal generation (Ctrl+C, etc.)
         *   IEXTEN   - Enable implementation-defined extensions
         *   TOSTOP   - Send SIGSTOP when background process writes to terminal
         */

        tty.c_lflag |= NOFLSH;
        /* Set:
         *   NOFLSH   - Don't flush I/O buffers on signal
         */

        tcflush((int)fd, TCIOFLUSH);

        if (tcsetattr((int)fd, TCSANOW, &tty) != 0)
        {
            WC_ERROR("SerialPort::Open: tcsetattr failed (errno=%d)", errno);
            ioctl((int)fd, TIOCNXCL);
            close((int)fd);
            fd = -1;
            return false;
        }
        WC_DEBUG("SerialPort::Open: tcsetattr succeeded");

        /* Back to blocking writes now that CLOCAL is set */
        int flags = fcntl(open_fd, F_GETFL);
        if (flags >= 0)
        {
            fcntl(open_fd, F_SETFL, flags & ~O_NONBLOCK);
        }

        tcflush((int)fd, TCIOFLUSH);

        /* Allow the USB-serial adapter and MCU to settle after port open.
         * CH340-based devices may trigger a microcontroller reset on the first
         * open after a fresh USB plug-in. The bootloader typically needs
         * ~200-500ms before the application firmware starts responding. */
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        tcflush((int)fd, TCIOFLUSH);

        WC_DEBUG("SerialPort::Open: Successfully opened %s (fd=%d)", portName, (int)fd);
#endif
        return true;
    }

    void SerialPort::Close()
    {
        intptr_t oldFd = fd.exchange(-1);
        if (oldFd != -1)
        {
#ifdef _WIN32
            CloseHandle((HANDLE)oldFd);
#else
            /* TIOCEXCL belongs to the tty, not to this descriptor: clear it so it
             * doesn't outlive us if another program also has the port open */
            ioctl((int)oldFd, TIOCNXCL);
            close((int)oldFd);
            haveOriginalSettings = false;
#endif
        }

#ifndef _WIN32
        if (inUseLockFd != -1)
        {
            close(inUseLockFd);
            inUseLockFd = -1;
        }
#endif

        /* Clear the receive buffer when port is closed to prevent stale data from
           affecting subsequent reads if the same port is reopened */
        {
            std::lock_guard<std::mutex> lock(rxMutex);
            rxBuffer.clear();
        }
    }

    void SerialPort::MarkInUse(const char *portName)
    {
#ifndef _WIN32
        if (fd == -1 || inUseLockFd != -1)
        {
            return;
        }

        /* Readable by everyone: other users' scans only need to test the lock */
        std::string path = InUseMarkerPath(portName);
        /* Create it only if it is missing: with fs.protected_regular set, the
         * kernel refuses O_CREAT on another user's file in /tmp */
        int lockFd = OpenInUseMarker(path);
        if (lockFd < 0 && errno == ENOENT)
        {
            lockFd = OpenInUseMarker(path, O_CREAT);
        }
        if (lockFd < 0)
        {
            WC_DEBUG("SerialPort::MarkInUse: cannot open %s (errno=%d)", path.c_str(), errno);
            return;
        }

        /* A scan testing the marker right now holds it for a moment */
        int locked = flock(lockFd, LOCK_EX | LOCK_NB);
        for (int i = 0; i < 10 && locked != 0 && (errno == EWOULDBLOCK || errno == EINTR); i++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            locked = flock(lockFd, LOCK_EX | LOCK_NB);
        }
        if (locked != 0)
        {
            WC_DEBUG("SerialPort::MarkInUse: %s already locked (errno=%d)", path.c_str(), errno);
            close(lockFd);
            return;
        }
        inUseLockFd = lockFd;
#else
        (void)portName;
#endif
    }

    void SerialPort::RestoreOriginalSettings()
    {
#ifndef _WIN32
        if (fd != -1 && haveOriginalSettings)
        {
            struct termios settings = originalSettings;
            settings.c_cflag &= ~HUPCL;
            tcsetattr((int)fd, TCSANOW, &settings);
        }
#endif
    }

    bool SerialPort::IsHungUp()
    {
        if (fd == -1)
        {
            return false;
        }
#ifdef _WIN32
        return false;
#else
        struct pollfd pfd = {(int)fd, 0, 0};
        return poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL));
#endif
    }

    bool SerialPort::Write(const unsigned char *data, int len)
    {
        if (fd == -1)
        {
            return false;
        }

#ifdef _WIN32
        HANDLE h = (HANDLE)(intptr_t)fd;
        DWORD written = 0;
        if (!WriteFile(h, data, (DWORD)len, &written, NULL))
        {
            WC_ERROR("SerialPort::Write (win): WriteFile failed (err=%lu)", GetLastError());
            return false;
        }
#else
        int written = 0;
        while (written < len)
        {
            ssize_t n = write((int)fd, data + written, len - written);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                WC_DEBUG("Write: fd=%d, write failed (errno=%d)", (int)fd, errno);
                break;
            }
            if (n == 0)
            {
                break;
            }
            written += (int)n;
        }
        WC_DEBUG("Write: fd=%d, wrote %d/%d bytes", (int)fd, written, len);
#endif

        /* Wait for all data to be sent */
        Drain();
        return (int)written == len;
    }

    int SerialPort::Read(unsigned char *buf, int maxlen, char stop_char, int timeoutMs)
    {
        return ReadImpl(buf, maxlen, stop_char, timeoutMs, true, nullptr);
    }

    int SerialPort::ReadMessage(unsigned char *buf, int maxlen, char stop_char, int timeoutMs, bool &ioError)
    {
        ioError = false;
        return ReadImpl(buf, maxlen, stop_char, timeoutMs, false, &ioError);
    }

    int SerialPort::ReadImpl(unsigned char *buf, int maxlen, char stop_char, int timeoutMs,
                             bool returnPartial, bool *ioError)
    {
        if (maxlen >= 1)
            buf[0] = '\0';
        if (fd == -1 || maxlen <= 1)
        {
            if (ioError && fd == -1)
                *ioError = true;
            return 0;
        }

#ifdef _WIN32
        HANDLE h = (HANDLE)(intptr_t)fd;
#endif
        auto start = std::chrono::steady_clock::now();

        /* Temporary read buffer */
        unsigned char tmp[512];

        while (true)
        {
            /* Check remaining time */
            auto elapsed = std::chrono::steady_clock::now() - start;
            int elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
            int remainingMs = timeoutMs - elapsedMs;
            if (remainingMs <= 0)
                break;

            /* First, check if we already have a complete message in rxBuffer */
            {
                std::lock_guard<std::mutex> lock(rxMutex);
                auto pos = rxBuffer.find(stop_char);
                if (pos != std::string::npos)
                {
                    /* Found a complete message */
                    size_t copyLen = std::min((size_t)maxlen - 1, pos + 1);
                    memcpy(buf, rxBuffer.data(), copyLen);
                    buf[copyLen] = '\0';

                    /* Remove the message from rxBuffer, keep anything after the stop_char */
                    rxBuffer.erase(0, copyLen);
                    return (int)copyLen;
                }
            }
#ifdef _WIN32
            /* Try to read more data from the port */
            DWORD toRead = 0;
            COMSTAT status;
            DWORD errors = 0;
            if (ClearCommError(h, &errors, &status))
            {
                toRead = status.cbInQue;
            }

            if (toRead == 0)
            {
                // No data available, wait a bit and retry
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            DWORD chunk = std::min((DWORD)sizeof(tmp), toRead);
            DWORD n = 0;
            if (!ReadFile(h, tmp, chunk, &n, NULL))
            {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING)
                    continue;
                WC_ERROR("SerialPort::Read: ReadFile failed (err=%lu)", err);
                break;
            }
#else
            struct pollfd pfd = {(int)fd, POLLIN, 0};
            int pollResult = poll(&pfd, 1, remainingMs);
            if (pollResult < 0 && errno == EINTR)
                continue; /* interrupted by a signal - recompute remaining time and retry */
            if (pollResult < 0)
            {
                if (ioError)
                    *ioError = true;
                break;
            }
            if (pollResult == 0)
                break; /* timeout */

            /* A USB-serial adapter that was unplugged hangs up the tty: poll reports
             * it as readable forever while read() returns 0, so bail out instead of
             * spinning until the timeout. */
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
            {
                WC_DEBUG("SerialPort::Read: port hung up or errored (revents=0x%x)", pfd.revents);
                if (ioError)
                    *ioError = true;
                break;
            }

            /* Find how many bytes are available to read */
            int avail = 0;
            if (ioctl((int)fd, FIONREAD, &avail) < 0)
            {
                avail = 0;
            }

            int toRead = std::min(avail > 0 ? avail : 1, (int)sizeof(tmp));
            toRead = std::min(toRead, maxlen - 1); /* avoid exceeding caller buffer */

            ssize_t n = ::read((int)fd, tmp, toRead);
            if (n < 0)
            {
                if (errno == EINTR || errno == EAGAIN)
                    continue;
                if (ioError)
                    *ioError = true;
                break;
            }
#endif
            if (n == 0)
                continue;

            /* Append to rxBuffer and check for stop_char */
            {
                std::lock_guard<std::mutex> lock(rxMutex);
                rxBuffer.append((const char *)tmp, n);
            }

            /* Keep looping until we find stop_char or timeout */
        }

        /* On timeout, return any buffered partial data (if available) */
        if (returnPartial)
        {
            std::lock_guard<std::mutex> lock(rxMutex);
            size_t copyLen = std::min((size_t)maxlen - 1, rxBuffer.size());
            if (copyLen > 0)
            {
                memcpy(buf, rxBuffer.data(), copyLen);
                buf[copyLen] = '\0';
                rxBuffer.erase(0, copyLen);
                return (int)copyLen;
            }
        }

        buf[0] = '\0';
        return 0;
    }

    void SerialPort::Flush()
    {
        if (fd != -1)
        {
#ifdef _WIN32
            HANDLE h = (HANDLE)(intptr_t)fd;
            PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
#else
            tcflush((int)fd, TCIOFLUSH);
#endif
        }
    }

    void SerialPort::Drain()
    {
        if (fd != -1)
        {
#ifdef _WIN32
            HANDLE h = (HANDLE)(intptr_t)fd;
            // Wait briefly; FlushFileBuffers already used after write
            FlushFileBuffers(h);
#else
            tcdrain((int)fd);
#endif
        }
    }

    void SerialPort::ClearRxBuffer()
    {
        std::lock_guard<std::mutex> lock(rxMutex);
        rxBuffer.clear();
    }

} /* namespace WandererCover */
