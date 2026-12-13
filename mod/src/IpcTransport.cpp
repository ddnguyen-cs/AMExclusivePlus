#include "IpcTransport.h"

#include <sddl.h>

#include <vector>

namespace ammod::ipc {

std::wstring CurrentUserSid() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD bytes{};
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<std::byte> buffer(bytes);
    if (!bytes || !GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes)) {
        CloseHandle(token);
        return {};
    }
    CloseHandle(token);
    auto* user = reinterpret_cast<TOKEN_USER*>(buffer.data());
    LPWSTR text{};
    if (!ConvertSidToStringSidW(user->User.Sid, &text) || !text) return {};
    std::wstring result(text);
    LocalFree(text);
    return result;
}

std::wstring PipeName() {
    const auto sid = CurrentUserSid();
    return sid.empty() ? std::wstring{} : L"\\\\.\\pipe\\AppleMusicExclusive.v1." + sid;
}

Message NewMessage(MessageType type, Role role) {
    Message message{};
    message.type = type;
    message.role = role;
    message.senderPid = GetCurrentProcessId();
    GetSystemTimeAsFileTime(&message.timestampUtc);
    CoCreateGuid(&message.requestId);
    return message;
}

bool ReadMessage(HANDLE pipe, Message& message) {
    DWORD read{};
    if (!ReadFile(pipe, &message, sizeof(message), &read, nullptr) || read != sizeof(message)) return false;
    return IsValid(message);
}

bool ReadMessageTimeout(HANDLE pipe, Message& message, DWORD timeoutMs) {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) return false;
    OVERLAPPED ov{};
    ov.hEvent = event;
    DWORD read{};
    if (ReadFile(pipe, &message, sizeof(message), &read, &ov)) {
        CloseHandle(event);
        return read == sizeof(message) && IsValid(message);
    }
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        CloseHandle(event);
        return false;
    }
    const DWORD wait = WaitForSingleObject(event, timeoutMs);
    if (wait == WAIT_OBJECT_0) {
        const bool ok = GetOverlappedResult(pipe, &ov, &read, FALSE) != FALSE;
        CloseHandle(event);
        return ok && read == sizeof(message) && IsValid(message);
    }
    CancelIoEx(pipe, &ov);
    (void)GetOverlappedResult(pipe, &ov, &read, TRUE);
    CloseHandle(event);
    SetLastError(wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_OPERATION_ABORTED);
    return false;
}

bool WriteMessage(HANDLE pipe, const Message& message) {
    if (!IsValid(message)) return false;
    DWORD written{};
    return WriteFile(pipe, &message, sizeof(message), &written, nullptr) && written == sizeof(message);
}

bool WriteMessageOverlapped(HANDLE pipe, const Message& message,
                            HANDLE writeEvent, DWORD timeoutMs) {
    if (!IsValid(message) || pipe == INVALID_HANDLE_VALUE || !pipe) return false;
    HANDLE localEvent{};
    HANDLE event = writeEvent;
    if (!event) {
        localEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!localEvent) return false;
        event = localEvent;
    } else {
        ResetEvent(event);
    }
    OVERLAPPED ov{};
    ov.hEvent = event;
    DWORD written{};
    if (WriteFile(pipe, &message, sizeof(message), &written, &ov)) {
        if (localEvent) CloseHandle(localEvent);
        return written == sizeof(message);
    }
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        if (localEvent) CloseHandle(localEvent);
        return false;
    }
    const DWORD wait = WaitForSingleObject(event, timeoutMs);
    bool ok = false;
    if (wait == WAIT_OBJECT_0) {
        ok = GetOverlappedResult(pipe, &ov, &written, FALSE) != FALSE &&
             written == sizeof(message);
    } else {
        CancelIoEx(pipe, &ov);
        (void)GetOverlappedResult(pipe, &ov, &written, TRUE);
    }
    if (localEvent) CloseHandle(localEvent);
    return ok;
}

bool ConnectPipeOverlapped(HANDLE pipe, HANDLE shutdownEvent) {
    if (pipe == INVALID_HANDLE_VALUE || !pipe) return false;
    HANDLE connectEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connectEvent) return false;
    OVERLAPPED ov{};
    ov.hEvent = connectEvent;
    if (ConnectNamedPipe(pipe, &ov)) {
        CloseHandle(connectEvent);
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_PIPE_CONNECTED) {
        CloseHandle(connectEvent);
        return true;
    }
    if (err != ERROR_IO_PENDING) {
        CloseHandle(connectEvent);
        return false;
    }
    HANDLE waitHandles[2] = {connectEvent, shutdownEvent};
    const DWORD count = shutdownEvent ? 2u : 1u;
    const DWORD wait = WaitForMultipleObjects(count, waitHandles, FALSE, INFINITE);
    bool connected = false;
    if (wait == WAIT_OBJECT_0) {
        DWORD ignored{};
        connected = GetOverlappedResult(pipe, &ov, &ignored, FALSE) != FALSE;
    } else {
        CancelIoEx(pipe, &ov);
        DWORD ignored{};
        (void)GetOverlappedResult(pipe, &ov, &ignored, TRUE);
    }
    CloseHandle(connectEvent);
    return connected;
}

AsyncMessageReader::AsyncMessageReader(HANDLE pipe) noexcept : pipe_(pipe) {
    readEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

AsyncMessageReader::~AsyncMessageReader() {
    CancelAndWait();
    if (readEvent_) {
        CloseHandle(readEvent_);
        readEvent_ = nullptr;
    }
}

ReadPollResult AsyncMessageReader::Poll(Message& outMessage) noexcept {
    if (!readEvent_ || pipe_ == INVALID_HANDLE_VALUE || !pipe_) {
        return ReadPollResult::Disconnected;
    }
    if (pending_) {
        if (WaitForSingleObject(readEvent_, 0) != WAIT_OBJECT_0) {
            return ReadPollResult::Pending;
        }
        DWORD bytesRead{};
        const BOOL ok = GetOverlappedResult(pipe_, &overlapped_, &bytesRead, FALSE);
        pending_ = false;
        ResetEvent(readEvent_);
        if (!ok || bytesRead != sizeof(Message)) {
            return ReadPollResult::Disconnected;
        }
        if (IsValid(buffer_)) {
            outMessage = buffer_;
            return ReadPollResult::MessageReady;
        }
        // Invalid frame; fall through to post next read or disconnect.
        return ReadPollResult::Disconnected;
    }

    ResetEvent(readEvent_);
    overlapped_ = {};
    overlapped_.hEvent = readEvent_;
    DWORD bytesRead{};
    if (ReadFile(pipe_, &buffer_, sizeof(buffer_), &bytesRead, &overlapped_)) {
        ResetEvent(readEvent_);
        if (bytesRead == sizeof(Message) && IsValid(buffer_)) {
            outMessage = buffer_;
            return ReadPollResult::MessageReady;
        }
        return ReadPollResult::Disconnected;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_IO_PENDING) {
        pending_ = true;
        return ReadPollResult::Pending;
    }
    return ReadPollResult::Disconnected;
}

void AsyncMessageReader::CancelAndWait() noexcept {
    if (pending_ && pipe_ != INVALID_HANDLE_VALUE && pipe_) {
        CancelIoEx(pipe_, &overlapped_);
        DWORD ignored{};
        (void)GetOverlappedResult(pipe_, &overlapped_, &ignored, TRUE);
        pending_ = false;
    }
}

PipeSecurity::PipeSecurity() {
    const auto sid = CurrentUserSid();
    if (sid.empty()) return;
    const auto sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + sid + L")";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &descriptor_, nullptr)) return;
    attributes_.nLength = sizeof(attributes_);
    attributes_.lpSecurityDescriptor = descriptor_;
    attributes_.bInheritHandle = FALSE;
    valid_ = true;
}

PipeSecurity::~PipeSecurity() {
    if (descriptor_) LocalFree(descriptor_);
}

} // namespace ammod::ipc
