#include "pipe_server.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace roadpilot::input {

constexpr DWORD kReplyTimeoutMs = 100;

struct PipeServer::Impl {
  std::string name;
  MessageSink& sink;
  HANDLE stop_event = nullptr;
  std::thread thread;
  std::atomic<bool> running{false};
  // Whether the pipe could be created: the answer of the thread to start().
  std::mutex mutex;
  std::condition_variable changed;
  bool attempted = false;
  bool created = false;
  DWORD error = 0;

  void report(bool ok, DWORD code) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      attempted = true;
      created = ok;
      error = ok ? 0 : code;
    }
    changed.notify_all();
  }

  Impl(std::string n, MessageSink& s) : name(std::move(n)), sink(s) {}

  // Waits for `event` or stop. Returns true if the operation event fired.
  bool wait(HANDLE event) {
    HANDLE handles[2] = {event, stop_event};
    return WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0;
  }

  // Sends one reply. A client that does not read its replies must not stall the pipe
  // thread: the write is abandoned and the caller drops the connection.
  bool send(HANDLE pipe, HANDLE io_event, const std::uint8_t* data, DWORD size) {
    OVERLAPPED ov{};
    ov.hEvent = io_event;
    ResetEvent(io_event);
    DWORD written = 0;
    if (WriteFile(pipe, data, size, &written, &ov)) return written == size;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    HANDLE handles[2] = {io_event, stop_event};
    if (WaitForMultipleObjects(2, handles, FALSE, kReplyTimeoutMs) != WAIT_OBJECT_0) {
      CancelIoEx(pipe, &ov);
    }
    return GetOverlappedResult(pipe, &ov, &written, TRUE) && written == size;
  }

  void serve(HANDLE pipe, HANDLE io_event) {
    OVERLAPPED ov{};
    ov.hEvent = io_event;
    ResetEvent(io_event);
    BOOL ok = ConnectNamedPipe(pipe, &ov);
    DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    if (err == ERROR_IO_PENDING) {
      if (!wait(io_event)) {
        CancelIoEx(pipe, &ov);
        DWORD ignored;
        GetOverlappedResult(pipe, &ov, &ignored, TRUE);
        return;
      }
    } else if (err != ERROR_PIPE_CONNECTED && err != ERROR_SUCCESS) {
      return;
    }

    sink.on_connect();
    std::uint8_t buffer[64];
    std::uint8_t reply[64];
    for (;;) {
      ov = OVERLAPPED{};
      ov.hEvent = io_event;
      ResetEvent(io_event);
      DWORD got = 0;
      ok = ReadFile(pipe, buffer, sizeof(buffer), &got, &ov);
      err = ok ? ERROR_SUCCESS : GetLastError();
      if (err == ERROR_IO_PENDING) {
        if (!wait(io_event)) {
          CancelIoEx(pipe, &ov);
          GetOverlappedResult(pipe, &ov, &got, TRUE);
          break;
        }
        ok = GetOverlappedResult(pipe, &ov, &got, FALSE);
        err = ok ? ERROR_SUCCESS : GetLastError();
      }
      if (err == ERROR_MORE_DATA) {
        sink.on_message(buffer, sizeof(buffer) + 1, reply, sizeof(reply));  // invalid
        break;                                        // drop the connection
      }
      if (err != ERROR_SUCCESS) break;  // broken pipe / failure
      const std::size_t answer = sink.on_message(buffer, got, reply, sizeof(reply));
      if (answer > 0 && !send(pipe, io_event, reply, static_cast<DWORD>(answer))) break;
    }
    sink.on_disconnect();
    DisconnectNamedPipe(pipe);
  }

  void run() {
    HANDLE io_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (running.load() && io_event) {
      // Duplex only for status replies, which are sent solely in answer to a status query.
      HANDLE pipe = CreateNamedPipeA(
          name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
          PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
          256, 256, 0, nullptr);
      if (pipe == INVALID_HANDLE_VALUE) {
        report(false, GetLastError());
        if (WaitForSingleObject(stop_event, 500) == WAIT_OBJECT_0) break;
        continue;
      }
      report(true, 0);
      serve(pipe, io_event);
      CloseHandle(pipe);
    }
    if (!io_event) report(false, GetLastError());
    if (io_event) CloseHandle(io_event);
  }
};

PipeServer::PipeServer(std::string pipe_name, MessageSink& sink)
    : impl_(std::make_unique<Impl>(std::move(pipe_name), sink)) {}

PipeServer::~PipeServer() { stop(); }

bool PipeServer::wait_created(unsigned timeout_ms, unsigned long* error) {
  std::unique_lock<std::mutex> lock(impl_->mutex);
  impl_->changed.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                          [this] { return impl_->attempted; });
  if (error) *error = impl_->error;
  return impl_->attempted && impl_->created;
}

const std::string& PipeServer::name() const { return impl_->name; }

bool PipeServer::start() {
  if (impl_->running.exchange(true)) return true;
  impl_->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!impl_->stop_event) {
    impl_->running = false;
    return false;
  }
  impl_->thread = std::thread([this] { impl_->run(); });
  return true;
}

void PipeServer::stop() {
  if (!impl_->running.exchange(false)) return;
  SetEvent(impl_->stop_event);
  if (impl_->thread.joinable()) impl_->thread.join();
  CloseHandle(impl_->stop_event);
  impl_->stop_event = nullptr;
}

}  // namespace roadpilot::input
