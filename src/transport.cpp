// Bandwidth Governor - TCP transport implementation.
// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
#include "bg/transport.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstring>

namespace bg {

#ifdef _WIN32
using rawhandle = SOCKET;
constexpr rawhandle kInvalid = INVALID_SOCKET;
#else
using rawhandle = int;
constexpr rawhandle kInvalid = -1;
#endif

namespace {
rawhandle native(void* h) { return static_cast<rawhandle>(reinterpret_cast<uintptr_t>(h)); }
void* as_void(rawhandle h) { return reinterpret_cast<void*>(static_cast<uintptr_t>(h)); }
std::atomic<bool> g_net_inited{false};
}  // namespace

void net_init() {
#ifdef _WIN32
  if (g_net_inited.exchange(true)) return;
  WSADATA wsadata;
  if (WSAStartup(MAKEWORD(2, 2), &wsadata) != 0) {
    throw error("Winsock initialisation failed");
  }
#else
  g_net_inited = true;
#endif
}

TcpSocket::TcpSocket() : handle_(as_void(kInvalid)) {}
TcpSocket::~TcpSocket() { close(); }
TcpSocket::TcpSocket(TcpSocket&& other) noexcept { move_from(other); }
TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
  if (this != &other) {
    close();
    move_from(other);
  }
  return *this;
}
void TcpSocket::move_from(TcpSocket& other) noexcept {
  handle_ = other.handle_;
  other.handle_ = as_void(kInvalid);
}
bool TcpSocket::valid() const noexcept { return native(handle_) != kInvalid; }
void TcpSocket::close() noexcept {
  if (native(handle_) != kInvalid) {
#ifdef _WIN32
    ::closesocket(native(handle_));
#else
    ::close(native(handle_));
#endif
    handle_ = as_void(kInvalid);
  }
}

bool TcpSocket::connect_to(const std::string& host, uint16_t port) {
  net_init();
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0)
    return false;
  bool ok = false;
  for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
    rawhandle s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == kInvalid) continue;
    if (::connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0) {
      handle_ = as_void(s);
      ok = true;
      break;
    }
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
  }
  freeaddrinfo(res);
  set_no_delay();
  return ok;
}

bool TcpSocket::bind_listen(uint16_t port, const std::string& host) {
  net_init();
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = INADDR_ANY;
  addr.sin_port = htons(port);
  if (!host.empty() && ::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) return false;
  rawhandle s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalid) return false;
  int yes = 1;
#ifdef _WIN32
  // On Windows SO_REUSEADDR lets a second process take a port that is in use.
  ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof(yes));
#else
  ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#endif
  if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(s, 16) != 0) {
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
    return false;
  }
  handle_ = as_void(s);
  return true;
}

bool TcpSocket::readable(int wait_ms) const {
  if (valid()) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(native(handle_), &set);
    timeval tv{};
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    const int n = ::select(static_cast<int>(native(handle_)) + 1, &set, nullptr, nullptr, &tv);
    if (n >= 0) return n > 0;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));  // an error must not make a loop spin
  return false;
}

bool TcpSocket::set_send_timeout(int ms) {
#ifdef _WIN32
  const DWORD value = static_cast<DWORD>(ms);
#else
  timeval value{};
  value.tv_sec = ms / 1000;
  value.tv_usec = (ms % 1000) * 1000;
#endif
  return ::setsockopt(native(handle_), SOL_SOCKET, SO_SNDTIMEO,
                      reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
}

bool TcpSocket::accept_one(TcpSocket& out) {
  rawhandle c = ::accept(native(handle_), nullptr, nullptr);
  if (c == kInvalid) return false;
  out.close();
  out.handle_ = as_void(c);
  out.set_no_delay();
  return true;
}

bool TcpSocket::set_no_delay() {
  if (!valid()) return false;
  int one = 1;
  return ::setsockopt(native(handle_), IPPROTO_TCP, TCP_NODELAY,
                      reinterpret_cast<const char*>(&one), sizeof(one)) == 0;
}

bool TcpSocket::shutdown_send() {
#ifdef _WIN32
  return ::shutdown(native(handle_), SD_SEND) == 0;
#else
  return ::shutdown(native(handle_), SHUT_WR) == 0;
#endif
}

bool TcpSocket::shutdown_both() {
#ifdef _WIN32
  const bool ok = ::shutdown(native(handle_), SD_BOTH) == 0;
  ::CancelIoEx(reinterpret_cast<HANDLE>(native(handle_)), nullptr);
  return ok;
#else
  return ::shutdown(native(handle_), SHUT_RDWR) == 0;
#endif
}

uint16_t TcpSocket::local_port() const {
  if (!valid()) return 0;
  sockaddr_in a{};
  socklen_t len = sizeof(a);
  if (::getsockname(native(handle_), reinterpret_cast<sockaddr*>(&a), &len) != 0) return 0;
  return ntohs(a.sin_port);
}

bool TcpSocket::send_all(const uint8_t* data, size_t n) {
  size_t off = 0;
  while (off < n) {
    int sent = ::send(native(handle_), reinterpret_cast<const char*>(data + off),
                      static_cast<int>(n - off), 0);
    if (sent <= 0) return false;
    off += static_cast<size_t>(sent);
  }
  return true;
}

bool TcpSocket::recv_exact(uint8_t* data, size_t n) {
  size_t off = 0;
  while (off < n) {
    int r = ::recv(native(handle_), reinterpret_cast<char*>(data + off),
                   static_cast<int>(n - off), 0);
    if (r == 0) return false;  // peer closed
    if (r < 0) return false;
    off += static_cast<size_t>(r);
  }
  return true;
}

// ---------------------------------------------------------------------------
// frame I/O
// ---------------------------------------------------------------------------
bool send_frame(TcpSocket& s, WireType type, const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> frame = encode_frame(type, payload);
  return s.send_all(frame.data(), frame.size());
}

std::optional<DecodedFrame> recv_frame(TcpSocket& s) {
  uint8_t hdr[16];
  if (!s.recv_exact(hdr, 16)) return std::nullopt;
  BinarySource hs(hdr, 16);
  uint32_t magic = hs.u32();
  uint32_t ver = hs.u32();
  uint32_t type = hs.u32();
  uint32_t len = hs.u32();
  if (magic != kWireMagic) throw value_error("bad wire magic on stream");
  if (ver != kWireVersion) throw value_error("bad wire version on stream");
  if (len > (1u << 28)) throw value_error("wire frame too large");
  // The memory grows with the bytes that arrive, not with the length that a peer claims.
  std::vector<uint8_t> payload;
  while (payload.size() < len) {
    const std::size_t have = payload.size();
    payload.resize(have + std::min<std::size_t>(len - have, 1u << 20));
    if (!s.recv_exact(payload.data() + have, payload.size() - have)) return std::nullopt;
  }
  uint8_t crcb[4];
  if (!s.recv_exact(crcb, 4)) return std::nullopt;
  BinarySource cs(crcb, 4);
  uint32_t crc = cs.u32();
  std::vector<uint8_t> hdr2;
  {
    BinarySink h;
    h.u32(type);
    h.u32(len);
    hdr2 = h.data();
  }
  Crc32 c;
  c.update(hdr2.data(), hdr2.size());
  c.update(payload.data(), payload.size());
  if (crc != c.value()) throw value_error("wire frame checksum mismatch on stream");
  DecodedFrame df;
  df.type = static_cast<WireType>(type);
  df.payload = std::move(payload);
  return df;
}

// ---------------------------------------------------------------------------
// CoordinatorServer
// ---------------------------------------------------------------------------
// A live worker connection owns its accepted socket. The per-connection write
// mutex serialises every write to the peer so the scheduler thread and the
// connection thread cannot interleave their frames on the stream.
struct CoordinatorServer::Conn {
  TcpSocket socket;
  std::mutex write_mutex;
  std::atomic<bool> ended{false};  // its thread is about to return
};

namespace {
constexpr int kSendTimeoutMs = 5000;  // a peer that stops reading is dropped after this
}

CoordinatorServer::CoordinatorServer(Governor& gov) : gov_(gov) {}
CoordinatorServer::~CoordinatorServer() { stop(); }

bool CoordinatorServer::listen(uint16_t port, const std::string& host) {
  bool ok = listen_.bind_listen(port, host);
  if (ok) port_ = listen_.local_port();
  return ok;
}

uint16_t CoordinatorServer::port() const { return port_; }

void CoordinatorServer::start() {
  running_.store(true);
  accept_thread_ = std::thread([this] { accept_loop(); });
  scheduler_thread_ = std::thread([this] { scheduler_loop(); });
}

void CoordinatorServer::stop() {
  running_.store(false);
  std::lock_guard<std::mutex> stopping(stop_mutex_);  // a second caller returns when all is done
  if (accept_thread_.joinable()) accept_thread_.join();  // polls running_; no connection comes after it
  listen_.close();
  {
    // Every connection, also one that never registered a worker, may be blocked in recv or send.
    std::lock_guard<std::mutex> lk(conn_mutex_);
    for (auto& [thread, conn] : conn_threads_) { (void)thread; conn->socket.shutdown_both(); }
  }
  if (scheduler_thread_.joinable()) scheduler_thread_.join();
  std::lock_guard<std::mutex> lk(conn_mutex_);
  for (auto& [thread, conn] : conn_threads_) { (void)conn; thread.join(); }
  conn_threads_.clear();
}

void CoordinatorServer::join() {
  while (running_) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  stop();
}

void CoordinatorServer::accept_loop() {
  while (running_) {
    {
      std::lock_guard<std::mutex> lk(conn_mutex_);
      for (auto it = conn_threads_.begin(); it != conn_threads_.end();) {
        if (!it->second->ended) { ++it; continue; }
        it->first.join();
        it = conn_threads_.erase(it);
      }
    }
    if (!listen_.readable(50)) continue;
    try {
      auto conn = std::make_shared<Conn>();
      if (!listen_.accept_one(conn->socket)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      conn->socket.set_send_timeout(kSendTimeoutMs);
      std::lock_guard<std::mutex> lk(conn_mutex_);
      conn_threads_.reserve(conn_threads_.size() + 1);
      conn_threads_.emplace_back(std::thread([this, conn] {
        try {
          handle_connection(conn);
        } catch (const std::exception&) {
          conn->socket.shutdown_both();
        }
        conn->ended = true;
      }), conn);
    } catch (const std::exception&) {
      // no thread or memory for it: the connection is closed and the server goes on
    }
  }
}

// A frame that could not be sent as a whole leaves the stream unusable: the connection ends, and its
// thread then reports the worker as lost.
void CoordinatorServer::send_or_drop(Conn& conn, WireType type, const std::vector<uint8_t>& payload) {
  std::lock_guard<std::mutex> lk(conn.write_mutex);
  if (!send_frame(conn.socket, type, payload)) conn.socket.shutdown_both();
}

void CoordinatorServer::handle_connection(ConnPtr conn) {
  TcpSocket& s = conn->socket;
  // Every write to this peer socket must be serialised with the scheduler
  // thread's writes, or the two frames interleave on the stream.
  auto send_on = [&](WireType type, const std::vector<uint8_t>& payload) {
    send_or_drop(*conn, type, payload);
  };
  std::unordered_map<WorkerId, WorkerBootId> registered_here;  // incarnations registered on this connection
  while (running_) {
    std::optional<DecodedFrame> opt;
    try {
      opt = recv_frame(s);
    } catch (const std::exception&) {
      break;
    }
    if (!opt) break;
    WireType t = opt->type;
    const std::vector<uint8_t>& body = opt->payload;
    try {
      switch (t) {
        case WireType::Register: {
          auto reg = payload::decode_register(body.data(), body.size());
          payload::RegisterAck ack;
          ack.ok = true;
          ack.coordinator = gov_.coordinator();
          ack.epoch = gov_.epoch();
          ack.generation = gov_.capacity_generation();
          // The acknowledgement is the first frame the worker gets: the scheduler sees the
          // connection only from here on and waits for the write mutex.
          std::lock_guard<std::mutex> wlk(conn->write_mutex);
          {
            std::lock_guard<std::mutex> lk(workers_mutex_);
            gov_.register_worker(WorkerRegistration{reg.worker, reg.boot, reg.inventory,
                                                    reg.protocol, reg.backend});
            registered_here[reg.worker] = reg.boot;
            workers_[reg.worker] = conn;  // this connection now owns the worker slot
          }
          if (!send_frame(s, WireType::RegisterAck, payload::encode_register_ack(ack)))
            s.shutdown_both();
          break;  // keep reading this worker's progress/completion on the same connection
        }
        case WireType::SubmitFlow: {
          auto spec = payload::decode_flow_spec(body.data(), body.size());
          AdmissionResult r = gov_.submit_flow(spec);
          payload::AdmissionWire w;
          w.admitted = r.admitted;
          w.flow = spec;
          w.decision = r.decision;
          w.reservation = r.reservation;
          send_on(WireType::SubmitAck, payload::encode_admission(w));
          break;
        }
        case WireType::Progress: {
          auto rep = payload::decode_report(body.data(), body.size());
          bool ok = gov_.report_progress(rep.flow, rep.attempt, rep.fgen, rep.boot, rep.bytes);
          payload::Ack ack; ack.ok = ok;
          send_on(WireType::Ack, payload::encode_ack(ack));
          break;
        }
        case WireType::Completion: {
          auto rep = payload::decode_report(body.data(), body.size());
          bool ok = gov_.report_completion(rep.flow, rep.attempt, rep.fgen, rep.boot, rep.bytes);
          payload::Ack ack; ack.ok = ok;
          send_on(WireType::Ack, payload::encode_ack(ack));
          break;
        }
        case WireType::QueryResources: {
          payload::Response resp;
          resp.ok = true;
          resp.body = payload::encode_resource_snapshot(gov_.list_resources());
          send_on(WireType::Response, payload::encode_response(resp));
          break;
        }
        case WireType::QueryFlows: {
          payload::Response resp;
          resp.ok = true;
          resp.body = payload::encode_flow_snapshot(gov_.list_flows());
          send_on(WireType::Response, payload::encode_response(resp));
          break;
        }
        case WireType::QueryReservations: {
          payload::Response resp;
          resp.ok = true;
          resp.body = payload::encode_reservation_snapshot(gov_.list_reservations());
          send_on(WireType::Response, payload::encode_response(resp));
          break;
        }
        case WireType::Snapshot: {
          auto bytes = gov_.save();
          payload::Response resp;
          resp.ok = true;
          resp.body = bytes;
          send_on(WireType::Response, payload::encode_response(resp));
          break;
        }
        case WireType::Save: case WireType::Load: {
          payload::Response resp;
          resp.ok = true;
          if (t == WireType::Save) gov_.save_file("bandwidth.entity");
          else gov_.load_file("bandwidth.entity");
          send_on(WireType::Response, payload::encode_response(resp));
          break;
        }
        default:
          break;
      }
    } catch (const std::exception& e) {
      payload::Ack ack;
      ack.ok = false;
      ack.reason = e.what();
      send_on(WireType::Ack, payload::encode_ack(ack));
    }
  }
  // A worker whose connection is gone is lost: its flows are retried elsewhere (not when the
  // coordinator itself is stopping). Only the incarnation registered here is deregistered; one
  // that has registered over a newer connection stays.
  s.shutdown_both();
  std::lock_guard<std::mutex> lk(workers_mutex_);
  for (const auto& [worker, boot] : registered_here) {
    auto it = workers_.find(worker);
    if (it != workers_.end() && it->second != conn) continue;
    if (it != workers_.end()) workers_.erase(it);
    if (running_) gov_.deregister_worker(worker, boot);
  }
}

void CoordinatorServer::scheduler_loop() {
  while (running_) {
    try {
      gov_.tick();
      dispatch_flows();
    } catch (const std::exception&) {
      // a round that failed is tried again; the scheduler never ends before the server
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// Tells the workers what changed: a flow to run, a new rate, a pause (rate 0) or a cancellation.
void CoordinatorServer::dispatch_flows() {
  std::unordered_set<FlowId> current;  // flows that a worker holds with good reason
  auto cancel = [](const FlowId& id, const Dispatched& d) {
    send_or_drop(*d.conn, WireType::FlowCancel,
                 payload::encode_grant({id, d.attempt, d.fgen, d.boot, Capacity{}}));
  };
  for (const FlowSnapshot& f : gov_.list_flows()) {
    const bool scheduled = f.state == FlowState::Running || f.state == FlowState::Throttled;
    if ((!scheduled && f.state != FlowState::Preempted) || !f.assigned_worker) continue;
    // Take a reference to the connection (keeps the socket alive), then send OUTSIDE the worker-map
    // lock so a slow peer cannot stall every other connection.
    ConnPtr conn;
    {
      std::lock_guard<std::mutex> lk(workers_mutex_);
      auto it = workers_.find(*f.assigned_worker);
      if (it == workers_.end()) continue;
      conn = it->second;
    }
    auto dit = dispatched_.find(f.spec.id);
    const bool held = dit != dispatched_.end() && dit->second.attempt == f.spec.attempt && dit->second.conn == conn;
    if (held && !(scheduled && dit->second.paused)) {
      current.insert(f.spec.id);
      dit->second.paused = !scheduled;
      if (dit->second.grant == f.granted.value()) continue;
      send_or_drop(*conn, WireType::FlowGrant,
                   payload::encode_grant({f.spec.id, f.spec.attempt, f.spec.generation, f.assigned_boot, f.granted}));
      dit->second.grant = f.granted.value();
      continue;
    }
    if (!scheduled || !f.reservation) continue;
    if (dit != dispatched_.end() && !held) cancel(f.spec.id, dit->second);
    // The dispatch carries the worker's CURRENT assigned boot; the worker's reports are checked
    // against it.
    payload::Dispatch d;
    d.flow = f.spec;
    d.attempt = f.spec.attempt;
    d.fgen = f.spec.generation;
    d.boot = f.assigned_boot;
    d.grant = f.granted;
    d.reservation = *f.reservation;
    send_or_drop(*conn, WireType::FlowDispatch, payload::encode_dispatch(d));
    dispatched_[f.spec.id] = {conn, f.spec.attempt, f.spec.generation, f.assigned_boot, f.granted.value()};
    current.insert(f.spec.id);
  }
  // Whatever else a worker was given has ended, was cancelled or runs somewhere else.
  for (auto it = dispatched_.begin(); it != dispatched_.end();) {
    if (current.count(it->first)) { ++it; continue; }
    cancel(it->first, it->second);
    it = dispatched_.erase(it);
  }
}

}  // namespace bg
