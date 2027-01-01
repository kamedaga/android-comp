#include "android.h"
#include "lifecycle.h"
#include <l4/sys/vcon.h>
#include <l4/re/env>
#include <fcntl.h>
#include <algorithm>
#include <cerrno>
#include <string_view>

namespace Capcomp {
Log_mode android_log_mode = Log_mode::Full;
namespace {
// シリアル出力は同期 IPC。起動経過の表示に不要なログは整形前に除外する。
bool boot_tag(std::string_view tag, unsigned priority)
{
    return tag == "artd" || tag == "dex2oat64" || tag == "profman" || tag == "ArtService"
        || tag == "AndroidRuntime" || tag == "Zygote" || tag == "SystemServer"
        || tag == "PackageManager" || tag == "ActivityManager" || tag == "ActivityTaskManager"
        || tag == "SurfaceFlinger" || tag == "Choreographer" || tag == "HWUI"
        || (tag == "SystemServiceManager" && priority >= 5);
}

// 同じサービスへの再接続が複数のスレッドから続く。直前の一行だけでなく、
// Taskごとに少数のメッセージを覚え、同文の再出力時に省略件数を添える。
bool repeated(std::string &line)
{
    struct Entry {
        std::string text;
        time_t printed;
        uint64_t used;
        unsigned skipped;
    };
    static Entry recent[32];
    static uint64_t sequence;
    timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return false;
    auto oldest = &recent[0];
    for (auto &entry : recent) {
        if (entry.text == line) {
            entry.used = ++sequence;
            if (now.tv_sec - entry.printed < 10) {
                ++entry.skipped;
                return true;
            }
            if (entry.skipped)
                line += " (suppressed " + std::to_string(entry.skipped) + " repeats)";
            entry.skipped = 0;
            entry.printed = now.tv_sec;
            return false;
        }
        if (entry.used < oldest->used)
            oldest = &entry;
    }
    *oldest = {line, now.tv_sec, ++sequence, 0};
    return false;
}

// 送信中は他のsyscallを進める。複数IPCにまたがるログ同士だけを直列化する。
long send_log(L4::Cap<L4::Vcon> log, std::string const &line, size_t total)
{
    static pthread_mutex_t output = PTHREAD_MUTEX_INITIALIZER;
    if (int error = pthread_mutex_lock(&output))
        return -error;
    long result = total;
    for (size_t i = 0; i < line.size();) {
        size_t chunk = std::min<size_t>(L4_VCON_WRITE_SIZE, line.size() - i);
        long n = l4_vcon_write(log.cap(), line.data() + i, chunk);
        if (n <= 0) {
            result = -EIO;
            break;
        }
        i += n;
    }
    pthread_mutex_unlock(&output);
    return result;
}

// /dev/kmsg の優先度は syslog 形式。起動ログでは warning 以上をシリアルに送る。
struct Kmsg final : File_ops {
    L4::Cap<L4::Vcon> log;
    explicit Kmsg(L4::Cap<L4::Vcon> output) : log(output) {}
    long mode() const override { return 0020600; }

    long write(Thread_state &thread, Registers const &r) override
    {
        if (r.rdx > 4096) return -EINVAL;
        if (!r.rdx) return 0;
        std::string line(r.rdx, '\0');
        if (!Guest_access(*thread.process->address_space).copy_in(line.data(), r.rsi, r.rdx))
            return -EFAULT;
        if (android_log_mode == Log_mode::Boot && line.size() >= 3
            && line[0] == '<' && line[1] >= '5' && line[1] <= '7' && line[2] == '>')
            return r.rdx;
        State_release unlock;
        return send_log(log, line, r.rdx);
    }
};
}

long open_kmsg(Thread_state &thread, unsigned flags)
{
    auto log = L4Re::Env::env()->get_cap<L4::Vcon>("linux_kmsg");
    if (!log.is_valid()) return -EACCES;
    auto file = std::make_shared<File_description>();
    file->object = std::make_shared<File_object>();
    file->object->kind = File_object::Kind::External;
    file->object->ops = std::make_shared<Kmsg>(log);
    file->object->path = "dev/kmsg";
    file->flags = O_WRONLY;
    return thread.files->install(std::move(file), flags & O_CLOEXEC);
}

// liblogのwritevは一つのデータグラム。時刻やTIDは送信側の申告値なので
// 身元判定には使わず、LauncherがそのTaskへ渡した出力先にだけ書く。
long write_android_log(L4::Cap<L4::Vcon> log, Io_vector const *vectors, size_t count, size_t total)
{
    constexpr size_t Header = 11; // id(1), tid(2), seconds(4), nanoseconds(4)
    if (total > Header + 4068)
        return -EMSGSIZE;
    if (total < Header + 2)
        return -EINVAL;
    std::string packet;
    packet.reserve(total);
    for (size_t i = 0; i < count; ++i)
        if (vectors[i].size)
            packet.append(reinterpret_cast<char const *>(vectors[i].base), vectors[i].size);
    // ゲストのデータは退避済み。整形・重複判定・Vcon出力を他のsyscallから独立させる。
    State_release unlock;
    // main, radio, system, crashのテキスト形式だけを扱う。
    if (packet[0] != 0 && packet[0] != 1 && packet[0] != 3 && packet[0] != 4)
        return -EOPNOTSUPP;
    auto end = packet.find('\0', Header + 1);
    if (end == packet.npos)
        return -EINVAL;
    unsigned priority = static_cast<unsigned char>(packet[Header]);
    // crashバッファとFatalは、簡略表示でもスタックトレースを含めて残す。
    bool compact = android_log_mode != Log_mode::Full && packet[0] != 4 && priority < 7;
    if (compact && (priority == 2 || priority == 3))
        return total;
    std::string_view tag(packet.data() + Header + 1, end - Header - 1);
    if (compact && android_log_mode == Log_mode::Boot && !boot_tag(tag, priority))
        return total;
    std::string line;
    line += priority < 8 ? "??VDIWEF"[priority] : '?';
    line += '/';
    line += tag;
    line += ": ";
    line += packet.c_str() + end + 1;
    if (compact) {
        auto newline = line.find('\n');
        if (newline != line.npos) {
            bool more = newline + 1 < line.size();
            line.resize(newline);
            if (more)
                line += " [...]";
        }
        static pthread_mutex_t history = PTHREAD_MUTEX_INITIALIZER;
        if (int error = pthread_mutex_lock(&history))
            return -error;
        bool skip = repeated(line);
        pthread_mutex_unlock(&history);
        if (skip)
            return total;
    }
    if (line.back() != '\n')
        line += '\n';
    return send_log(log, line, total);
}
}
