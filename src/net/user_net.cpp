// Runs libslirp on its own thread. libslirp is not thread-safe, so only that
// thread touches it; the vCPU just queues frames and signals.
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>

#include <glib.h>
#include <slirp/libslirp.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "firewall.h"
#include "vw/net.h"

// libslirp listens with a queue of one connection, so Windows resets some of the
// connections a browser opens at the same time. The linker sends libslirp's calls
// here instead (--wrap in the Makefile).
extern "C" int __real_slirp_listen_wrap(slirp_os_socket s, int backlog);
extern "C" int __wrap_slirp_listen_wrap(slirp_os_socket s, int) {
    return __real_slirp_listen_wrap(s, SOMAXCONN);
}

namespace vw {
namespace {

using net::Firewall;

constexpr size_t kMaxQueued = 1024;       // frames from the guest; more are dropped
constexpr uint64_t kLocalRefreshMs = 5000;   // how often to look at this PC's addresses

struct Winsock {
    Winsock() {
        WSADATA d;
        if (WSAStartup(MAKEWORD(2, 2), &d)) throw std::runtime_error("cannot start Windows networking");
    }
    ~Winsock() { WSACleanup(); }
    Winsock(const Winsock&) = delete;
    Winsock& operator=(const Winsock&) = delete;
};

struct Event {
    HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Event() { if (!h) throw std::runtime_error("cannot create a network event"); }
    ~Event() { CloseHandle(h); }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
};

// Every IPv4 address of this PC with its subnet; nullopt if Windows will not say.
std::optional<std::vector<net::Range>> local_ranges() {
    ULONG size = 32 * 1024;
    std::vector<uint8_t> buffer;
    ULONG result;
    do {
        buffer.resize(size);
        result = GetAdaptersAddresses(AF_INET,
                                      GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                      nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    } while (result == ERROR_BUFFER_OVERFLOW);
    if (result == ERROR_NO_DATA) return std::vector<net::Range>{};
    if (result != NO_ERROR) return std::nullopt;
    std::vector<net::Range> out;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next)
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            auto* s = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            // Some VPNs report a /0 subnet; that must not block the whole internet.
            unsigned prefix = u->OnLinkPrefixLength;
            if (prefix < 8 || prefix > 32) prefix = 32;
            out.push_back({ntohl(s->sin_addr.s_addr), prefix});
        }
    return out;
}

in_addr address(uint32_t host_order) {
    in_addr a;
    a.s_addr = htonl(host_order);
    return a;
}

class UserNetImpl final : public UserNet {
public:
    UserNetImpl() {
        // libslirp reports odd guest traffic through GLib, which would print over
        // the guest's console.
        g_log_set_default_handler([](const gchar*, GLogLevelFlags, const gchar*, gpointer) {}, nullptr);
        refresh_local();
    }
    ~UserNetImpl() override { stop(); }

    std::vector<PortForward> start(std::function<void(const uint8_t*, size_t)> deliver,
                                   const std::vector<PortForward>& forwards) override {
        if (thread_.joinable()) return {};
        deliver_ = std::move(deliver);
        quit_ = false;
        create_slirp();
        std::vector<PortForward> failed;
        std::vector<uint16_t> open;
        for (PortForward f : forwards) {
            // Bound to 127.0.0.1, so other machines cannot connect.
            if (slirp_add_hostfwd(slirp_, 0, address(INADDR_LOOPBACK), f.host, address(net::kGuest), f.guest))
                failed.push_back(f);
            else
                open.push_back(f.guest);
        }
        firewall_.set_forwarded(std::move(open));
        thread_ = std::thread([this] { run(); });
        return failed;
    }

    void stop() override {
        if (!thread_.joinable()) return;
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        SetEvent(wake_.h);
        thread_.join();
        slirp_cleanup(slirp_);
        slirp_ = nullptr;
        timers_.clear();
    }

    void transmit(const uint8_t* frame, size_t len) override {
        {
            std::lock_guard lock(mutex_);
            if (quit_ || queue_.size() >= kMaxQueued) return;
            queue_.emplace_back(frame, frame + len);
        }
        SetEvent(wake_.h);
    }

private:
    struct Timer {
        SlirpTimerId id;
        SlirpTimerCb callback;   // null: use slirp_handle_timer
        void* data;
        int64_t due_ms;          // -1 while not set
    };

    static UserNetImpl& self(void* p) { return *static_cast<UserNetImpl*>(p); }
    static int64_t now_ms() { return int64_t(GetTickCount64()); }

    void create_slirp() {
        callbacks_ = {};
        callbacks_.send_packet = [](const void* buf, size_t len, void* p) -> slirp_ssize_t {
            auto* frame = static_cast<const uint8_t*>(buf);
            if (self(p).firewall_.to_guest(frame, len)) self(p).deliver_(frame, len);
            return slirp_ssize_t(len);
        };
        callbacks_.guest_error = [](const char*, void*) {};
        callbacks_.clock_get_ns = [](void*) -> int64_t { return now_ms() * 1'000'000; };
        callbacks_.timer_new = [](SlirpTimerCb cb, void* data, void* p) -> void* {
            return self(p).add_timer({SLIRP_TIMER_RA, cb, data, -1});
        };
        callbacks_.timer_new_opaque = [](SlirpTimerId id, void* data, void* p) -> void* {
            return self(p).add_timer({id, nullptr, data, -1});
        };
        callbacks_.timer_free = [](void* t, void* p) {
            std::erase_if(self(p).timers_, [t](auto& x) { return x.get() == t; });
        };
        callbacks_.timer_mod = [](void* t, int64_t due, void*) { static_cast<Timer*>(t)->due_ms = due; };
        callbacks_.notify = [](void* p) { SetEvent(self(p).wake_.h); };
        callbacks_.init_completed = [](Slirp*, void*) {};
        // Ties a socket to our event, so that one wait covers all of them.
        callbacks_.register_poll_socket = [](slirp_os_socket s, void* p) {
            WSAEventSelect(s, self(p).sockets_.h,
                           FD_READ | FD_WRITE | FD_ACCEPT | FD_CONNECT | FD_CLOSE | FD_OOB);
        };
        callbacks_.unregister_poll_socket = [](slirp_os_socket s, void*) { WSAEventSelect(s, nullptr, 0); };

        SlirpConfig c{};
        c.version = 6;
        c.in_enabled = true;
        c.vnetwork = address(net::kNetwork);
        c.vnetmask = address(net::kNetmask);
        c.vhost = address(net::kGateway);
        c.vdhcp_start = address(net::kGuest);
        c.vnameserver = address(net::kNameServer);
        c.vhostname = "virtual-will";
        c.disable_host_loopback = true;   // the gateway is not a way into this PC
        slirp_ = slirp_new(&c, &callbacks_, this);
        if (!slirp_) throw std::runtime_error("cannot start the user-mode network");
    }

    Timer* add_timer(Timer t) {
        timers_.push_back(std::make_unique<Timer>(t));
        return timers_.back().get();
    }
    void run_timers() {
        // A callback may add or free timers, so look from the start after each one.
        for (bool again = true; again;) {
            again = false;
            for (auto& t : timers_) {
                if (t->due_ms < 0 || t->due_ms > now_ms()) continue;
                t->due_ms = -1;
                if (t->callback) t->callback(t->data);
                else slirp_handle_timer(slirp_, t->id, t->data);
                again = true;
                break;
            }
        }
    }

    // If Windows cannot list the addresses, keep the previous list.
    void refresh_local() {
        if (auto r = local_ranges()) firewall_.set_local(std::move(*r));
        refreshed_ = GetTickCount64();
    }

    void input(const std::vector<uint8_t>& frame) {
        switch (firewall_.from_guest(frame.data(), frame.size())) {
        case Firewall::Verdict::Allow:
            slirp_input(slirp_, frame.data(), int(frame.size()));
            break;
        case Firewall::Verdict::Reject: {
            const auto answer = net::make_rejection(frame.data(), frame.size());
            if (!answer.empty()) deliver_(answer.data(), answer.size());
            break;
        }
        case Firewall::Verdict::Drop:
            break;
        }
    }

    static int add_poll(slirp_os_socket s, int events, void* p) {
        short e = 0;   // WSAPoll rejects POLLPRI, POLLERR and POLLHUP as input
        if (events & SLIRP_POLL_IN) e |= POLLRDNORM;
        if (events & SLIRP_POLL_PRI) e |= POLLRDBAND;
        if (events & SLIRP_POLL_OUT) e |= POLLWRNORM;
        auto& polls = self(p).polls_;
        polls.push_back({s, e, 0});
        return int(polls.size()) - 1;
    }
    static int get_events(int i, void* p) {
        const auto& polls = self(p).polls_;
        if (i < 0 || size_t(i) >= polls.size()) return 0;
        const short r = polls[size_t(i)].revents;
        return (r & POLLRDNORM ? SLIRP_POLL_IN : 0) | (r & POLLRDBAND ? SLIRP_POLL_PRI : 0) |
               (r & POLLWRNORM ? SLIRP_POLL_OUT : 0) | (r & POLLERR ? SLIRP_POLL_ERR : 0) |
               (r & POLLHUP ? SLIRP_POLL_HUP : 0);
    }
    int poll_now() {
        return polls_.empty() ? 0 : WSAPoll(polls_.data(), ULONG(polls_.size()), 0);
    }

    void run() {
        std::deque<std::vector<uint8_t>> frames;
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                if (quit_) return;
                frames.swap(queue_);
            }
            if (GetTickCount64() - refreshed_ >= kLocalRefreshMs) refresh_local();
            for (const auto& f : frames) input(f);
            frames.clear();
            run_timers();

            uint32_t timeout = 1000;
            for (auto& t : timers_)
                if (t->due_ms >= 0)
                    timeout = uint32_t(std::clamp<int64_t>(t->due_ms - now_ms(), 0, timeout));
            polls_.clear();
            slirp_pollfds_fill_socket(slirp_, &timeout, add_poll, this);
            int ready = poll_now();
            if (ready == 0) {
                // Anything that happened since poll_now() has already set an event.
                const HANDLE events[] = {wake_.h, sockets_.h};
                WaitForMultipleObjects(2, events, FALSE, timeout);
                ready = poll_now();
            }
            if (ready < 0) Sleep(1);   // never spin on an unexpected error
            slirp_pollfds_poll(slirp_, ready < 0, get_events, this);
        }
    }

    Winsock winsock_;
    Event wake_, sockets_;
    std::function<void(const uint8_t*, size_t)> deliver_;

    std::mutex mutex_;                         // guards queue_ and quit_
    std::deque<std::vector<uint8_t>> queue_;   // from the guest
    bool quit_ = true;

    // The rest belongs to the network thread while it runs.
    SlirpCb callbacks_{};
    Slirp* slirp_ = nullptr;
    Firewall firewall_;
    uint64_t refreshed_ = 0;
    std::vector<std::unique_ptr<Timer>> timers_;
    std::vector<WSAPOLLFD> polls_;
    std::thread thread_;
};

}  // namespace

std::unique_ptr<UserNet> UserNet::create() { return std::make_unique<UserNetImpl>(); }

}  // namespace vw
