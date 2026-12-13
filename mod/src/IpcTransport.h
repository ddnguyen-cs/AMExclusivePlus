#pragma once

#include "IpcProtocol.h"

#include <windows.h>

#include <string>

namespace ammod::ipc {

std::wstring CurrentUserSid();
std::wstring PipeName();
Message NewMessage(MessageType type, Role role);
bool ReadMessage(HANDLE pipe, Message& message);
bool ReadMessageTimeout(HANDLE pipe, Message& message, DWORD timeoutMs);
bool WriteMessage(HANDLE pipe, const Message& message);
bool WriteMessageOverlapped(HANDLE pipe, const Message& message,
                            HANDLE writeEvent = nullptr, DWORD timeoutMs = 2000);
bool ConnectPipeOverlapped(HANDLE pipe, HANDLE shutdownEvent);

enum class ReadPollResult : std::uint8_t {
    Pending = 0,
    MessageReady = 1,
    Disconnected = 2,
};

// Persistent overlapped reader for FILE_FLAG_OVERLAPPED named pipes.
// Eliminates PeekNamedPipe + Sleep busy-polling while allowing callers to wait
// simultaneously on incoming pipe data and local wake/shutdown events.
class AsyncMessageReader final {
public:
    explicit AsyncMessageReader(HANDLE pipe) noexcept;
    ~AsyncMessageReader();

    AsyncMessageReader(const AsyncMessageReader&) = delete;
    AsyncMessageReader& operator=(const AsyncMessageReader&) = delete;

    bool IsValid() const noexcept { return readEvent_ != nullptr; }
    HANDLE Event() const noexcept { return readEvent_; }

    // Ensures a read is posted or harvests a completed read.
    // Call before waiting on Event() and again after Event() is signaled.
    ReadPollResult Poll(Message& outMessage) noexcept;
    void CancelAndWait() noexcept;

private:
    HANDLE pipe_{INVALID_HANDLE_VALUE};
    HANDLE readEvent_{};
    OVERLAPPED overlapped_{};
    Message buffer_{};
    bool pending_{};
};

class PipeSecurity final {
public:
    PipeSecurity();
    ~PipeSecurity();
    PipeSecurity(const PipeSecurity&) = delete;
    PipeSecurity& operator=(const PipeSecurity&) = delete;

    SECURITY_ATTRIBUTES* Attributes() noexcept { return valid_ ? &attributes_ : nullptr; }
    bool IsValid() const noexcept { return valid_; }

private:
    SECURITY_ATTRIBUTES attributes_{};
    PSECURITY_DESCRIPTOR descriptor_{};
    bool valid_{};
};

} // namespace ammod::ipc
