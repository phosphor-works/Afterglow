// SPDX-FileCopyrightText: 2026 fuddlesworth
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <AfterglowProto/Fd.h>
#include <AfterglowProto/Graphics.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <sys/types.h>

namespace AfterglowMux {

/// The argument that makes afterglow-mux the server of ImageDecoder, with
/// the daemon's process id after it.
inline constexpr std::string_view DecodeServerArgument = "--decode-images";

/// The formats that a program may send.
enum class ImageFormats : std::uint8_t {
    Png, ///< kitty graphics f=100: PNG only
    Common, ///< iTerm2 inline images: PNG, JPEG, GIF and WebP (their first frame) and BMP
};

/// Decodes @p data into RGBA8 with straight alpha, as the window's
/// decodeBoundedImage does with Qt. The daemon has no Qt: AfterglowImage
/// decodes with the libraries that Qt uses (libpng, libjpeg-turbo, libwebp),
/// in a process of its own. @p decoder runs with
/// DecodeImageArgument and limits on its memory, its CPU time and its core
/// files, so that a corrupt file ends that process, not the daemon and its
/// sessions. The daemon passes its own executable, which a rebuild cannot
/// replace while it runs. A process with threads cannot fork without an exec
/// safely. False when the format is not one of @p formats, when the image is
/// larger than the store takes, when the decoder fails or when it takes more
/// than DecodeWaitMs.
bool decodeImage(std::string_view data, ImageFormats formats, std::uint32_t& width, std::uint32_t& height,
                 std::vector<std::uint8_t>& rgba, const char* decoder = "/proc/self/exe");

    /// The server is @p executable with DecodeServerArgument: the daemon
    /// passes /proc/self/exe. It starts now, with the daemon, and again
    /// with a decode after it ended. A decode waits @p waitMs for the
    /// server's answer and the pixels.
    explicit ImageDecoder(std::string executable, int waitMs = WaitMs);
    /// Ends the server, which ends the decodes that still run.
    ~ImageDecoder();
    ImageDecoder(const ImageDecoder&) = delete;
    ImageDecoder& operator=(const ImageDecoder&) = delete;

    /// Decodes @p data. False when the format is not one of @p formats, when
    /// the image is larger than MaxBytes, when the decoder refuses or fails,
    /// when it takes longer than the wait, and at once when @p cancel (a
    /// descriptor, or -1) is readable: the pane that waits for it closes.
    bool decode(std::string_view data, ImageFormats formats, std::uint32_t& width, std::uint32_t& height,
                std::vector<std::uint8_t>& rgba, int cancel);

private:
    /// Starts the server. m_mutex held.
    bool startLocked();
    /// Ends the server and reaps it. m_mutex held.
    void stopLocked();
    /// Asks the server for a process that decodes @p input into @p output,
    /// and returns a pidfd of that process. None, with the server running,
    /// when it could not fork, when @p deadline passed before the request,
    /// and when @p cancel is readable (@p cancelled). A server that does not
    /// take the request or answer it by @p deadline ends: m_socket is then
    /// closed. m_mutex held.
    AfterglowProto::UniqueFd requestLocked(ImageFormats formats, int input, int output,
                                           std::chrono::steady_clock::time_point deadline, int cancel, bool& cancelled);
    /// The server's answer to a request: the pidfd of its process, or none.
    /// m_socket closes when the server ended. m_mutex held.
    AfterglowProto::UniqueFd answerLocked();

    const std::string m_executable;
    const int m_waitMs;
    std::mutex m_mutex; ///< guards the server: its socket takes one request, then its answer
    AfterglowProto::UniqueFd m_socket;
    pid_t m_server = -1;
    /// Answers that the requests of panes that closed left on the socket.
    int m_owedAnswers = 0;
    std::chrono::steady_clock::time_point m_lastReport; ///< m_mutex
};

/// The server of ImageDecoder: forks a decoding process for each request on
/// standard input, until the daemon @p parent closes it. Returns the exit
/// status.
int runImageServer(std::string_view parent);

} // namespace AfterglowMux
