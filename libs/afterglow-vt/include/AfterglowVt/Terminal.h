// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <AfterglowVt/Clipboard.h>
#include <AfterglowVt/Graphics.h>
#include <AfterglowVt/Notifications.h>
#include <AfterglowVt/ProgramStatus.h>
#include <AfterglowVt/Parser.h>
#include <AfterglowVt/Screen.h>
#include <AfterglowVt/Selection.h>
#include <AfterglowVt/ShellContext.h>
#include <AfterglowVt/Unicode.h>
#include <AfterglowVt/afterglowvt_export.h>

#include <AfterglowProto/RemoteOsc.h>

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AfterglowVt {

struct Rgb
{
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    bool operator==(const Rgb&) const = default;
};

enum class SemanticZoneKind {
    Prompt,
    Input,
    Output
};
struct SemanticPosition
{
    std::uint64_t row = 0;
    int col = 0;
};
/// A place in the text of the primary screen, for Terminal::textSince():
/// a stable row id and a column, with the epoch of the row ids
/// (Terminal::textEpoch()) that it was taken in.
struct TextMark
{
    std::uint64_t row = 0;
    int col = 0;
    std::uint64_t epoch = 0;
    bool operator==(const TextMark&) const = default;
};
struct SemanticRegion
{
    std::uint64_t id = 0;
    SemanticZoneKind kind = SemanticZoneKind::Prompt;
    SemanticPosition start, end;
    bool open = false;
    bool startTrimmed = false;
    bool available = true;
    std::optional<int> exitCode;
};

struct ExtraCursorColor
{
    enum class Mode : std::uint8_t {
        Main = 0,
        Reverse = 1,
        Rgb = 2,
        Palette = 5
    };
    Mode mode = Mode::Main;
    Color color;
    bool operator==(const ExtraCursorColor&) const = default;
};

enum class BidiMode : std::uint8_t {
    Off,
    Auto,
    LeftToRight,
    RightToLeft
};

enum class CursorShape : std::uint8_t {
    Block,
    Underline,
    Bar
};

/// How Terminal::text() writes cells. Plain by default: the characters,
/// soft-wrapped rows joined, trailing blanks trimmed.
struct TextFormat
{
    /// Each change of style as an SGR sequence (colors, attributes,
    /// underline style and color) and each link as OSC 8, reset at the end
    /// of each line. Trailing blanks with a background, in inverse video or
    /// with a link stay. A text that its limit cuts still ends the style and
    /// the link that it leaves open, within the limit.
    bool ansi = false;
    /// A carriage return where a row wraps into the next one.
    bool wrapMarkers = false;
    /// At the end: the cursor's place on the screen (CUP), its shape
    /// (DECSCUSR) and whether it shows (DECTCEM).
    bool cursor = false;
    /// A text over its limit keeps its last rows and drops the rows before
    /// them: the end of a command's output holds its result. The text
    /// starts at the start of a row. When the last row alone is over the
    /// limit, the text is the start of that row, cut at the limit.
    bool keepEnd = false;
};

/// What the shell in a terminal does, from its OSC 133 marks.
enum class ShellState : std::uint8_t {
    None, ///< no prompt mark since the last reset (no shell integration), or the program exited
    Prompt, ///< at a primary prompt or its command line (A or B, before C)
    Continuation, ///< at a secondary prompt (A;k=s): the shell waits for the rest of a command
    Running, ///< a command runs, or one ended and the next prompt has not come yet
};

/// The name of @p state in the control target's pane objects and events.
constexpr std::string_view shellStateName(ShellState state) noexcept
{
    switch (state) {
    case ShellState::Prompt:
        return "prompt";
    case ShellState::Continuation:
        return "continuation";
    case ShellState::Running:
        return "running";
    case ShellState::None:
        break;
    }
    return "none";
}

enum class MouseTracking : std::uint8_t {
    None,
    X10, ///< 9: press only
    Normal, ///< 1000: press and release
    Button, ///< 1002: plus motion while a button is held
    Any, ///< 1003: all motion
};

enum class MouseFormat : std::uint8_t {
    X10,
    Utf8, ///< 1005
    Sgr, ///< 1006
    Urxvt, ///< 1015
    SgrPixels, ///< 1016
};

struct Modes
{
    bool insert = false; ///< IRM
    bool newline = false; ///< LNM
    bool cursorKeysApp = false; ///< DECCKM
    bool keypadApp = false; ///< DECKPAM
    bool reverseVideo = false; ///< DECSCNM
    bool originMode = false; ///< DECOM
    bool autowrap = true; ///< DECAWM
    bool cursorVisible = true; ///< DECTCEM
    bool cursorBlink = true;
    bool altScreen = false;
    bool leftRightMargins = false; ///< DECLRMM
    bool bracketedPaste = false;
    bool focusEvents = false;
    bool synchronizedOutput = false; ///< 2026
    bool graphemeClustering = true; ///< 2027
    bool altScroll = false; ///< 1007
    bool reverseWrap = false; ///< 45: backspace into the soft-wrapped line above
    bool reverseWrapExtended = false; ///< 1045: backspace wraps across any line, top to bottom
    bool moreFix = false; ///< 41: a tab in the pending-wrap position wraps first
    bool vt52 = false; ///< DECANM reset: VT52 compatibility mode
    bool pasteEvents = false; ///< 5522: pastes arrive as OSC 5522 MIME lists
    bool themeReports = false; ///< 2031: report dark/light changes
    bool visibilityReports = false; ///< 2033: report visibility changes
    bool sizeReports = false; ///< 2048: report resizes in band
    /// xterm modifyOtherKeys: 0 off, 1 keys without a legacy encoding,
    /// 2 every modified key (except Shift alone on a printable key other than space).
    std::uint8_t modifyOtherKeys = 0;
    bool sixelDisplay = false; ///< DECSDM (80): images at the top left, no scrolling
    bool sixelPrivateColors = true; ///< 1070: each image starts from the default palette
    bool sixelCursorRight = false; ///< 8452: the cursor ends right of an image
    bool allow132 = false; ///< 40: DECCOLM may switch the width
    bool columns132 = false; ///< DECCOLM
    bool noClearOnColumnChange = false; ///< DECNCSM (95)
    bool backarrowSendsBs = false; ///< DECBKM (67)
    bool smoothScroll = false; ///< DECSCLM (4); accepted, scrolling is never slowed
    bool printFormFeed = false; ///< DECPFF (18); accepted, there is no printer
    bool printExtent = false; ///< DECPEX (19); accepted, there is no printer
    MouseTracking mouseTracking = MouseTracking::None;
    MouseFormat mouseFormat = MouseFormat::X10;
    /// Kitty keyboard flags in effect on the active screen (top of its stack).
    std::uint8_t kittyKeyboard = 0;
};

/// Callbacks out of the terminal. Invoked synchronously, while the caller
/// holds its terminal lock, from Terminal::feed() and also from reset(),
/// programExited(), resize(), setOptions(), setVisible() and
/// applyColorOsc(), and from StateReader::apply() on a replica: on whatever
/// thread calls those. A host whose callbacks emit signals must not let a
/// receiver on the calling thread take that lock again.
class ITerminalHost
{
public:
    virtual ~ITerminalHost() = default;
    /// Bytes the terminal answers with (device reports, colour queries).
    virtual void writeToPty(std::string_view bytes) = 0;
    virtual void titleChanged(std::string_view)
    {
    }
    /// The directory a program reported, when it changes: OSC 7 gives its
    /// file:// URI as sent (the host decides whether the host name is local);
    /// OSC 9;9, OSC 633 P;Cwd and OSC 1337 CurrentDir give a plain path.
    virtual void workingDirectoryChanged(std::string_view)
    {
    }
    virtual void bell()
    {
    }
    /// OSC 52 write. @p selection is the target list ("c", "p", "s"...).
    virtual void clipboardWrite(std::string_view selection, std::string_view data)
    {
    }
    /// A desktop notification (OSC 9 or OSC 777;notify). @p title may be empty.
    /// Both are clean text (detail::isCleanText): valid UTF-8 with no C0, DEL
    /// or C1 control, so no line feed. U+2028 and U+2029, which Qt breaks
    /// lines at, may occur.
    virtual void notify(std::string_view title, std::string_view body)
    {
    }
    /// The pointer shape the program asks for (OSC 22), a CSS cursor name;
    /// empty restores the default.
    virtual void pointerShapeChanged(std::string_view shape)
    {
    }
    /// Program status records (OSC 7501, or legacy OSC 9;4) changed; read
    /// them through Terminal::programStatus().
    virtual void programStatusChanged()
    {
    }
    /// OSC 555: flash the whole terminal.
    virtual void flash()
    {
    }
    /// Shell integration (OSC 133): a command began running, as typed after
    /// the prompt, and finished with an exit code (-1 when not reported).
    virtual void commandStarted(std::string_view command)
    {
    }
    virtual void commandFinished(int exitCode)
    {
    }
    /// A kitty desktop notification (OSC 99) to show, close or poll.
    virtual void desktopNotification(const NotificationRequest& request)
    {
    }
    /// What the host's OSC 99 support covers, as the query reply's key=value
    /// list ("a=focus,report:c=1:p=title,body..."); empty for no support.
    virtual std::string notificationCapabilities()
    {
        return {};
    }
    /// The answer to `aglow run`'s query for the socket of the ssh session
    /// that runs in this terminal (OSC 24569): its path on the remote host,
    /// else why there is none. Called on the reader thread: the reply goes
    /// out before the replies to what follows the query, such as DA1. No
    /// answer, the default, sends no reply: a host without remote commands
    /// does not speak the protocol, and the query's guard ends the wait.
    virtual std::optional<AfterglowProto::Remote::Answer> remoteSocket()
    {
        return std::nullopt;
    }
    /// The pane's contexts changed (OSC 3008, iTerm2 RemoteHost); read them
    /// through Terminal::contexts().
    virtual void contextChanged()
    {
    }
    /// iTerm2's SetUserVar (OSC 1337): a named value for the host to keep.
    virtual void userVarChanged(std::string_view name, std::string_view value)
    {
    }
    /// iTerm2's RequestUpload (OSC 1337, it2ul): the program asks for files,
    /// as a tar archive compressed with gzip. True when the host asks the
    /// user and answers on the program's input later: "ok", then the
    /// archive in base64 lines, then an empty line, or Ctrl+C (iTerm2's
    /// answer) when the person cancels. False refuses: nothing goes to the
    /// program, which waits until its user interrupts it. Neither the
    /// terminal nor a host sends Ctrl+C without a person's cancel, because
    /// the program's output must not signal the foreground job. A request
    /// in another format than tgz does not come here, and gets no answer.
    virtual bool uploadRequested()
    {
        return false;
    }
    /// The most user variables that a host keeps for a terminal: it ignores
    /// new names after them.
    static constexpr std::size_t MaxUserVars = 256;
    /// The longest name of a user variable, in bytes, that OSC 1337
    /// SetUserVar takes. Hosts that set one for a user hold to it too.
    static constexpr std::size_t MaxUserVarName = 128;
    /// A kitty clipboard request (OSC 5522): a read to answer (with a prompt)
    /// or a complete write. OSC 52 reads come here too (ClipboardRequest::osc52). Replies go through
    /// ClipboardAssembler's encoders. Returning false means the host has no such clipboard support.
    virtual bool clipboardRequest(const ClipboardRequest& request)
    {
        return false;
    }
    /// A kitty file transfer (OSC 5113) or drag and drop (OSC 72) command,
    /// with @p code its OSC number; code 0, with no payload, resets every
    /// session (RIS, a new program). A command over the protocol's limit
    /// (AfterglowProto::TransferMaxCommand, AfterglowProto::DndMaxCommand)
    /// arrives cut to limit + 1 bytes. The host must treat a payload over the
    /// limit as an oversized command and end it with the protocol's error.
    virtual void terminalProtocol(int code, std::string_view payload)
    {
    }
    /// A scroll moved cells of the active screen to other rows: SU, SD, IL
    /// and DL; the cursor going down past the bottom margin (LF, VT, FF,
    /// IND, NEL, an autowrap, a sixel, kitty or iTerm2 image that moves the
    /// cursor); the cursor going up past the top margin (RI, VT52 ESC I); a
    /// text sizing block (OSC 66) that scrolls to fit; and kitty's unscroll
    /// (CSI + T), whose history rows come back above the others: the rows
    /// that it drops at the bottom go as a region of those rows that moves
    /// down out of the screen. A scroll of the whole screen into the history
    /// keeps every row's id and is not reported. The terminal has moved its
    /// own images and shell marks; a host that keeps positions on that
    /// screen by stable row id (a selection: Selection::followScroll) moves
    /// them too. A replica's host hears of the scrolls of a frame once the
    /// frame applied (StateReader), with the screen that scrolled active:
    /// its rows, marks and modes are then those of the frame's end, not of
    /// the moment of the scroll.
    virtual void regionScrolled(const RegionScroll& scroll)
    {
    }
    /// A program asks for a new size in cells (DECCOLM, DECSCPP, DECSLPP,
    /// DECSNLS, XTWINOPS 4 and 8, and RIS after DECCOLM). Return true to let
    /// the terminal take that size; the host then follows it.
    virtual bool requestResize(int cols, int rows)
    {
        return false;
    }
    /// Size of the display the terminal is on, in pixels, for XTWINOPS
    /// reports and maximum sizes. Return false if unknown.
    virtual bool screenSize(int& width, int& height)
    {
        return false;
    }
    /// Decodes PNG data for the kitty graphics protocol into RGBA8. The core
    /// has no image codecs of its own; return false if decoding fails.
    virtual bool decodePng(std::string_view png, std::uint32_t& width, std::uint32_t& height,
                           std::vector<std::uint8_t>& rgba)
    {
        return false;
    }
    /// An iTerm2 download (OSC 1337 File or MultipartFile without inline=1)
    /// begins, before any of its data: @p name as the program gave it
    /// (decoded, maybe empty, not checked) and its declared @p size, or -1.
    /// Return true to hold the terminal's input until the host calls
    /// Terminal::answerDownload(), as iTerm2 asks first; the host stops
    /// reading meanwhile, so the program waits. False refuses it: its data
    /// goes nowhere. A download that ends before the answer gets
    /// downloadEnd(false).
    virtual bool downloadBegin(std::string_view name, std::int64_t size)
    {
        return false;
    }
    /// Decoded data of the accepted download, as it comes. False ends it as
    /// failed (downloadEnd(false)), and its other data goes nowhere.
    virtual bool downloadData(std::string_view bytes)
    {
        return false;
    }
    /// The download ends: @p complete when all its data came, valid and of
    /// its declared size.
    virtual void downloadEnd(bool complete)
    {
    }
    /// Decodes an image in any format the host reads (iTerm2 inline images:
    /// PNG, JPEG, GIF...) into RGBA8. Defaults to PNG only.
    virtual bool decodeImage(std::string_view data, std::uint32_t& width, std::uint32_t& height,
                             std::vector<std::uint8_t>& rgba)
    {
        return decodePng(data, width, height, rgba);
    }
    /// Decodes an iTerm2 inline image with each frame of an animation (GIF,
    /// WebP), as iTerm2 and WezTerm show it: every frame of the image's
    /// size, in @p frames, and the milliseconds that each shows, in
    /// @p delays. All the frames together hold at most @p maxBytes of RGBA8,
    /// and there are at most GraphicsStore::MaxFrames of them: an animation
    /// stops at the last frame that fits. The terminal keeps no more frames
    /// than that, and no delay above INT_MAX. Defaults to the first frame
    /// (decodeImage()).
    virtual bool decodeImageFrames(std::string_view data, std::size_t maxBytes, std::vector<ImageFrame>& frames,
                                   std::vector<std::uint32_t>& delays)
    {
        ImageFrame frame;
        if (!decodeImage(data, frame.width, frame.height, frame.rgba) || frame.byteSize() > maxBytes)
            return false;
        frames.push_back(std::move(frame));
        delays.push_back(0);
        return true;
    }
};

struct TerminalOptions
{
    std::size_t maxScrollback = 10000;
    Rgb defaultForeground{0xd8, 0xd8, 0xd8};
    Rgb defaultBackground{0x1c, 0x1c, 0x1c};
    std::array<Rgb, 16> basePalette{{
        {0x1c, 0x1c, 0x1c},
        {0xcc, 0x55, 0x55},
        {0x55, 0xcc, 0x55},
        {0xcd, 0xcd, 0x55},
        {0x54, 0x55, 0xcb},
        {0xcc, 0x55, 0xcc},
        {0x7a, 0xca, 0xca},
        {0xcc, 0xcc, 0xcc},
        {0x55, 0x55, 0x55},
        {0xff, 0x55, 0x55},
        {0x55, 0xff, 0x55},
        {0xff, 0xff, 0x55},
        {0x55, 0x55, 0xff},
        {0xff, 0x55, 0xff},
        {0x55, 0xff, 0xff},
        {0xff, 0xff, 0xff},
    }};
    /// Cursor colour; unset follows the foreground.
    std::optional<Rgb> cursorColor;
    /// Text under a block cursor; unset takes the background.
    std::optional<Rgb> cursorTextColor;
    /// Selection colours; unset ones invert the cell. OSC 17/19 override them.
    std::optional<Rgb> selectionForeground;
    std::optional<Rgb> selectionBackground;
    /// Bold text in colours 0-7 draws in their bright versions, 8-15.
    bool boldIsBright = false;
    /// Lowest contrast ratio (1-21) between text and its background; text
    /// below it is lightened or darkened when drawn. 1 leaves colours alone.
    double minimumContrast = 1.0;
    /// Characters that end a word for double-click selection, besides spaces.
    std::u32string wordBoundaries{DefaultWordBoundaries};
    /// East Asian Ambiguous characters (Greek, Cyrillic, box drawing, some
    /// symbols) take two cells, as CJK fonts and programs expect.
    bool ambiguousWide = false;
    BidiMode bidi = BidiMode::Off;
    /// The cursor DECSCUSR 0 and a reset return to.
    CursorShape cursorShape = CursorShape::Block;
    bool cursorBlink = true;
    /// DECRQCRA answers with checksums. A 1x1 rectangle gives a cell's
    /// character, so a program could read back the whole screen. Test hosts
    /// turn it on; off, the request is ignored.
    bool allowScreenReadback = false;
    /// Bytes of image data each screen's store keeps (kitty, sixel, iTerm2).
    std::size_t graphicsQuota = GraphicsStore::DefaultQuota;
    /// Kitty graphics may read files, temporary files and shared memory
    /// (t=f, t=t, t=s). Off, such transmissions are refused.
    bool graphicsFileTransfer = true;
    bool operator==(const TerminalOptions&) const = default;
};

/// The terminal state machine: owns the primary and alternate screens and
/// applies the parsed control stream to them. Not thread-safe; callers lock.
class AFTERGLOWVT_EXPORT Terminal
{
public:
    Terminal(int cols, int rows, ITerminalHost& host, const TerminalOptions& options = {});
    ~Terminal();

    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;

    /// Parses @p bytes. While the terminal holds its input (holdsInput()),
    /// it keeps them, and parses them at the first feed() after the answer;
    /// that feed may be empty.
    void feed(std::string_view bytes);
    /// Screen::flushPacking() of the primary screen: a host calls it after
    /// the last feed() of a pass of output.
    void flushHistoryPacking();
    /// Screen::finishPacking() of the primary screen.
    void finishHistoryPacking();
    /// The terminal waits for the host's answer to downloadBegin(): the host
    /// stops reading the program's output until it gives it.
    bool holdsInput() const noexcept
    {
        return m_download.waiting;
    }
    /// The host's answer to downloadBegin(). The held input parses at the
    /// next feed(), not in this call: the caller may be the thread that the
    /// download's data waits for.
    void answerDownload(bool accept);
    /// Stops a download whose data streams: the host cannot take it (a
    /// window's write failed). The rest of it goes nowhere, and no
    /// downloadEnd() comes.
    void stopDownload();

    /// Applies new defaults to a running terminal (live config reload, or
    /// the settings of a window that shows a session). The colours change
    /// under what programs set: a palette entry, the default foreground or
    /// the default background that still has its configured value takes the
    /// new one, also in the XTPUSHCOLORS stack, and one that a program set
    /// (OSC 4/10/11/12/17/19, OSC 21) stays. A program's colour that equals
    /// the configured one counts as configured. The cursor shape and blink a
    /// program chose stay unless the configured ones changed.
    void setOptions(const TerminalOptions& options);
    /// Applies only the options of @p options that a replica (StateSync)
    /// takes from its window: how the screen draws and selects
    /// (boldIsBright, minimumContrast, wordBoundaries and bidi), the width
    /// that clusterWidth() gives an East Asian Ambiguous character
    /// (ambiguousWide), and the scrollback, which drops the oldest history
    /// rows. A replica's colours, cursor, modes, cell widths and images are
    /// its writer's: setOptions would replace them with the configured ones,
    /// reset colours and report to the program. graphicsQuota is only kept
    /// in options(): the writer's quota decides which images a replica
    /// holds. On a terminal that parses, bidi also decides whether the
    /// directional controls that come next stay as cells. Nothing when none
    /// of them changed.
    void setViewOptions(const TerminalOptions& options);

    /// @param cellWidth, cellHeight cell size in pixels, reported by CSI 14/16 t.
    void resize(int cols, int rows, int cellWidth, int cellHeight);

    int cols() const noexcept
    {
        return m_active->cols();
    }
    int rows() const noexcept
    {
        return m_active->rows();
    }

    Screen& screen() noexcept
    {
        return *m_active;
    }
    const Screen& screen() const noexcept
    {
        return *m_active;
    }
    const Screen& primaryScreen() const noexcept
    {
        return *m_primary;
    }

    const Modes& modes() const noexcept
    {
        return m_modes;
    }
    const ExtraCursorColor& extraCursorColor() const
    {
        return m_extraCursorColor;
    }
    const ExtraCursorColor& extraCursorTextColor() const
    {
        return m_extraCursorTextColor;
    }
    const std::map<std::pair<int, int>, int>& extraCursors() const
    {
        return m_extraCursors;
    }
    /// Kitty extra cursors kept; more are ignored. Each one is a map node and
    /// a query reply entry, and a 9-byte sequence can ask for a million.
    static constexpr std::size_t MaxExtraCursors = 4096;
    CursorShape cursorShape() const noexcept
    {
        return m_cursorShape;
    }

    /// Bumped on every state change the renderer could see.
    std::uint64_t generation() const noexcept
    {
        return m_generation;
    }
    /// Bumped on every such change but those of images alone: a frame of
    /// an animation, the pixels and records that a replica's images take.
    /// What reads the text (hints, links, the input method, accessibility)
    /// stays valid across those.
    std::uint64_t textGeneration() const noexcept
    {
        return m_textGeneration;
    }
    /// Changes when what text(), textSince() and the screen show could
    /// differ: cells written or erased (also with the same text), rows
    /// moved, the history, the size, the cursor's place, the active screen
    /// and the viewport. Titles, colours, modes, replies and shell marks
    /// alone leave it. A cursor that moves away and back between two reads
    /// counts as no change.
    std::uint64_t contentGeneration() const noexcept;
    /// The epoch of the row ids of TextMark: it changes when the ids of the
    /// primary screen could name rows of other text, at a reflow (a new
    /// width), an unscroll (CSI + T) and an erase of the whole screen (ED 2,
    /// ED 0 from the top left corner, a reset).
    std::uint64_t textEpoch() const noexcept
    {
        return m_primary->layoutEpoch() + m_rowRenewals;
    }

    const std::string& title() const noexcept
    {
        return m_title;
    }
    const std::string& workingDirectory() const noexcept
    {
        return m_cwd;
    }
    /// Longest working directory a program can report, in bytes (a
    /// percent-encoded OSC 7 URI of a path up to PATH_MAX fits).
    static constexpr std::size_t MaxWorkingDirectory = 8192;
    /// OSC 133 regions kept; the oldest goes when a new one begins.
    static constexpr std::size_t MaxSemanticRegions = 1024;
    /// The newest MaxSemanticRegions retained OSC 133 regions, including
    /// trimmed descriptors.
    std::vector<SemanticRegion> semanticRegions() const;
    std::optional<std::string> semanticRegionText(std::uint64_t id, std::size_t maxBytes = 1024 * 1024,
                                                  bool* truncated = nullptr) const;
    /// semanticRegionText() written in @p format.
    std::optional<std::string> semanticRegionText(std::uint64_t id, std::size_t maxBytes, bool* truncated,
                                                  const TextFormat& format) const;
    /// The id of the output region of the command at @p row, a stable row
    /// id of the primary screen: the command whose prompt, input or output
    /// holds the row. A command runs from its prompt to the next prompt, or
    /// to the next output where a shell marks no prompts. nullopt when no
    /// command holds the row, or the command has no output region (no C
    /// mark). A command whose output is empty still has its region.
    std::optional<std::uint64_t> commandOutputAt(std::uint64_t row) const;
    /// The id of the first output region that has a row from @p top to
    /// @p bottom (stable row ids of the primary screen), as kitty's
    /// first_cmd_output_on_screen.
    std::optional<std::uint64_t> firstCommandOutputIn(std::uint64_t top, std::uint64_t bottom) const;
    /// True while the cursor is in a shell prompt or its input (OSC 133 A/B, before C).
    bool atShellPrompt() const noexcept
    {
        return m_semanticZone != SemanticZone::Output;
    }
    /// What the shell does, from its marks: Running while a command runs,
    /// also across a reset (RIS); else None until the shell marks a prompt
    /// after the last reset, and after the program exited.
    ShellState shellState() const noexcept;
    /// True when the command line holds typed text: text between the input
    /// mark (OSC 133 B) and the cursor, other than blanks. False without a
    /// B mark (the shell marks no input), and while the user's cursor is at
    /// the start of what they typed.
    bool shellInput() const;
    /// The exit code of the last command that ended, if its D mark gave
    /// one: none for a command that the next prompt ended without a D.
    std::optional<int> lastExitCode() const noexcept
    {
        return m_lastExitCode;
    }
    /// Grows with each new prompt, 0 before the first: OSC 133 A or OSC 633
    /// A as the first or after a command or an empty line, each OSC 133 N,
    /// and a P that starts a prompt, first or after a command (a shell that
    /// sends no A). A prompt that the shell draws again (a resize, Ctrl+L) keeps it.
    /// A new one says that the shell drew a prompt, also when the state that
    /// shellState() gives is the same as before: a command can start and end
    /// between two reads of its output.
    std::uint64_t lastPromptId() const noexcept
    {
        return m_lastPromptId;
    }
    /// The cursor's place on the primary screen, as a mark for textSince().
    TextMark textMark() const;
    /// The text of the primary screen from @p from to the cursor, with the
    /// blanks before the cursor on its row (the space of a prompt). The text
    /// of the screen on the alternate screen, which has no history, and of
    /// the live screen when the cursor went above the row of @p from. From
    /// @p from to the end of its row when the cursor is left of it on that
    /// row (a carriage return). @p trimmed: the row of @p from left the
    /// scrollback, and the text starts at the oldest row that is kept.
    /// @p stale: @p from is of another textEpoch(), and the text is empty.
    std::string textSince(const TextMark& from, std::size_t maxBytes, bool* truncated, bool* trimmed, bool* stale,
                          const TextFormat& format) const;
    /// A resize kept the prompt's previous layout for the shell to repaint,
    /// and the shell has not finished yet (OSC 133;B). Renderers can keep showing
    /// the previous frame meanwhile instead of showing a partial repaint.
    bool promptRedrawPending() const noexcept
    {
        return m_promptRedrawPending;
    }
    /// Changes each time synchronized output (mode 2026, or DCS = 1 s) begins
    /// a block. A renderer that holds frames while modes().synchronizedOutput
    /// is set restarts its timeout when this changes: an end and the next
    /// begin can both arrive between two of its frames.
    std::uint64_t synchronizedOutputSerial() const noexcept
    {
        return m_synchronizedOutputSerial;
    }
    /// What a plain click at (@p col, @p row) of the screen sends to a shell
    /// whose command line the user is at (OSC 133 marks), so that the shell
    /// moves its cursor there, as kitty's protocol has it: an SGR click when
    /// the shell asked for click_events (an absolute y for 1, a y relative to
    /// the top line of the current prompt for 2), else as many cursor keys as
    /// characters between the cursor and the click (kitty's special key
    /// CSI 1 u with special_key=1). Empty when the click is not on the
    /// command line: output, the alternate screen, history in view, mouse
    /// tracking on, a hidden cursor, no prompt start (OSC 133 A) on the
    /// screen at or above the cursor, or above the prompt, as kitty does.
    std::string promptClickInput(int col, int row) const;
    const ShellContexts& contexts() const noexcept
    {
        return m_contexts;
    }

    /// Sets or resets colours as a program does with OSC 4, 10, 11, 12, 17
    /// and 19, and OSC 104, 110, 111, 112, 117 and 119: for the host
    /// (`afterglow ctl set-colors`). @p payload is the text of the OSC
    /// without ESC ] and its end, such as "4;1;#ff0000" or "110". The
    /// program hears of the change as of its own (mode 2031). False, with
    /// nothing done, for another OSC and for a query, which would answer the
    /// program.
    bool applyColorOsc(std::string_view payload);
    /// A colour by the names of kitty's get-colors and set-colors:
    /// foreground, background, cursor, selection_foreground,
    /// selection_background, and color0 to color255. Unset for a colour that
    /// follows another (the cursor the text, the selection the inverse).
    struct NamedColor
    {
        std::string name;
        std::optional<Rgb> rgb;
    };
    std::vector<NamedColor> namedColors() const;
    /// The payload of applyColorOsc() that sets the colour of NamedColor
    /// @p name to @p rgb. Nothing for another name.
    static std::optional<std::string> colorOscOf(std::string_view name, Rgb rgb);
    /// The payloads that give each colour back its configured value.
    static std::vector<std::string> colorResetOscs();
    Rgb paletteColor(int index) const noexcept
    {
        return m_palette[std::size_t(index & 0xFF)];
    }
    Rgb defaultForeground() const noexcept
    {
        return m_defaultFg;
    }
    Rgb defaultBackground() const noexcept
    {
        return m_defaultBg;
    }
    /// Protocol override or configured cursor colour; null uses the foreground.
    const Rgb* cursorColor() const noexcept
    {
        if (m_protocolColors.cursorDynamic)
            return nullptr;
        return m_hasCursorColor ? &m_cursorColor : (m_options.cursorColor ? &*m_options.cursorColor : nullptr);
    }
    /// An OSC 21 transparent background colour. @c opacity is 0 to 1, or
    /// negative (-1) for the window's opacity ('@' with a value below 0).
    struct TransparentColor
    {
        Rgb color;
        double opacity = 1.0;
    };
    const auto& transparentColors() const noexcept
    {
        return m_protocolColors.transparent;
    }
    const Rgb* visualBellColor() const noexcept
    {
        return m_protocolColors.bell ? &*m_protocolColors.bell : nullptr;
    }
    /// Text colour under a block cursor, if configured.
    const Rgb* cursorTextColor() const noexcept
    {
        if (m_protocolColors.cursorTextSet)
            return m_protocolColors.cursorText ? &*m_protocolColors.cursorText : nullptr;
        return m_options.cursorTextColor ? &*m_options.cursorTextColor : nullptr;
    }
    Rgb resolve(Color color, bool foreground) const noexcept;
    const TerminalOptions& options() const noexcept
    {
        return m_options;
    }
    /// Cells a character with @p props takes under these options.
    int charWidth(const Unicode::Props& props) const noexcept
    {
        return props.width == 1 && props.ambiguous && m_options.ambiguousWide ? 2 : props.width;
    }
    /// Cells a grapheme cluster takes, by the rules print() follows as it
    /// joins the characters: VS15, VS16 and joined characters with a width
    /// of their own change the width of the first character.
    int clusterWidth(std::u32string_view cluster) const noexcept;

    /// Image state (kitty, sixel, iTerm2) of the active screen.
    const GraphicsStore& graphics() const noexcept
    {
        return m_graphics[m_modes.altScreen ? 1 : 0];
    }
    /// Image state of the primary screen, or of the alternate one.
    const GraphicsStore& graphics(bool alternate) const noexcept
    {
        return m_graphics[alternate ? 1 : 0];
    }

    /// What programs report doing (OSC 7501). Records belong to the terminal,
    /// not a screen.
    const ProgramStatus& programStatus() const noexcept
    {
        return m_programStatus;
    }
    /// The program attached to the terminal exited: every OSC 5113 and
    /// OSC 72 session resets (terminalProtocol(0, {}) to the host), in-flight
    /// status ends, an iTerm2 file sent in parts ends, and the shell
    /// integration state leaves the prompt (no redraw pending, no clicks).
    void programExited();
    /// Whether the user can see the terminal (mode 2033 reports changes).
    void setVisible(bool visible);
    /// The $TMPDIR of the programs, where kitty's temporary files (t=t),
    /// which the terminal deletes, can lie besides /tmp and /dev/shm. Empty,
    /// the default, for the terminal's own: a session's daemon runs with
    /// another one than its programs.
    void setTemporaryDirectory(const std::string& directory)
    {
        for (GraphicsStore& store : m_graphics)
            store.setTemporaryDirectory(directory);
    }

    enum class TextScope : std::uint8_t {
        Screen, ///< the visible rows of the active screen
        All, ///< the primary screen's history and visible rows
        LastOutput, ///< what the last command printed (OSC 133 C to D)
    };
    /// Plain text; soft-wrapped rows join, trailing blanks are trimmed.
    std::string text(TextScope scope, std::size_t maxBytes = 1024 * 1024, bool* truncated = nullptr) const;
    /// text() written in @p format, as kitty's get-text --ansi,
    /// --add-wrap-markers and --add-cursor write it. The text with the
    /// cursor's sequences stays within @p maxBytes: the cursor's go only
    /// whole. @p truncated: the limit left out a part of the text, not only
    /// the blank rows and line feeds that the end of the text trims.
    std::string text(TextScope scope, std::size_t maxBytes, bool* truncated, const TextFormat& format) const;
    /// The text of @p selection, on the active screen, as HTML: a <pre>
    /// in @p fontFamily (then monospace) and the default colours, with a
    /// span for each run of another colour or attribute. Colours resolve
    /// through the palette and the default colours that show now; inverse
    /// swaps them, and invisible text takes its background. Rows join and
    /// trim as Selection::text joins them. Empty when the selection is not
    /// valid. @p truncated: the text stopped at @p maxBytes, after a whole
    /// span.
    std::string selectionHtml(const Selection& selection, std::u32string_view wordBoundaries,
                              std::string_view fontFamily, std::size_t maxBytes, bool* truncated = nullptr) const;
    bool hasCommandOutput() const noexcept
    {
        return m_outputStart.valid;
    }
    /// The stable ids of the first and the last row of the primary screen
    /// that the last output (TextScope::LastOutput) spans, if there is one.
    std::optional<std::pair<std::uint64_t, std::uint64_t>> lastOutputRows() const
    {
        if (!m_outputStart.valid)
            return std::nullopt;
        return std::pair{m_outputStart.row, (m_outputEnd.valid ? m_outputEnd : cursorMark()).row};
    }
    /// Selection colours: set by OSC 17/19, else configured; unset ones invert the cell.
    const Rgb* selectionForeground() const noexcept
    {
        if (m_protocolColors.selectionFgDynamic)
            return nullptr;
        return m_hasSelectionFg ? &m_selectionFg
                                : (m_options.selectionForeground ? &*m_options.selectionForeground : nullptr);
    }
    const Rgb* selectionBackground() const noexcept
    {
        if (m_protocolColors.selectionBgDynamic)
            return nullptr;
        return m_hasSelectionBg ? &m_selectionBg
                                : (m_options.selectionBackground ? &*m_options.selectionBackground : nullptr);
    }
    /// Advances the animations of images drawn in the viewport of the active
    /// screen. Returns the next time (steady clock, ms) a frame is due, or 0
    /// when nothing in view is animating. An animation out of view asks for
    /// no frames, so the caller calls again when the viewport scrolls or the
    /// screen changes.
    std::uint64_t advanceAnimations(std::uint64_t nowMs);
    int cellWidth() const noexcept
    {
        return m_cellWidth;
    }
    int cellHeight() const noexcept
    {
        return m_cellHeight;
    }

    /// Scrolls the viewport through history. Positive scrolls back.
    void scrollViewport(long rows);
    /// Sets the viewport to @p rows back from the bottom (clamped to history).
    void setViewportOffset(std::size_t rows);
    void resetViewport();

    /// The user's reset: back to the initial state, as RIS.
    void reset();
    /// The user's clear: the screen and its history emptied, the cursor home.
    /// While a full-screen program has the alternate screen, only the main
    /// screen's history goes, as the program owns what is shown. The screen
    /// is erased as ED 2 erases it, under the program's settings: cells it
    /// protected with SPA stay, its background colour fills, and with origin
    /// mode on, home is the top left of its margins.
    void clearScreenAndHistory();
    /// The user's Clear Scrollback: the history of the primary screen goes,
    /// with the images in it, as ED 3 removes it. The screen stays, also
    /// the alternate screen that shows.
    void clearHistory();

private:
    friend class Parser<Terminal>;
    // The mux: the writer reads the alternate screen and the colors as they
    // are set, and the reader sets them on a replica (StateSync.h).
    friend class StateWriter;
    friend class StateReader;

    // Parser handler interface.
    void print(char32_t cp);
    void printAscii(const char* text, std::size_t length);
    void printCodepoints(const char32_t* cps, std::size_t n);
    void execute(std::uint8_t c);
    void escDispatch(const Intermediates& inter, std::uint8_t final);
    void csiDispatch(const Params& params, const Intermediates& inter, std::uint8_t final);
    void oscDispatch(std::string_view payload, bool belTerminated);
    /// oscDispatch() past its gates: also for the host's applyColorOsc().
    void oscCommand(std::string_view payload, bool belTerminated);
    void dcsDispatch(const Params& params, const Intermediates& inter, std::uint8_t final, std::string_view data);
    void apcDispatch(std::string_view payload);
    // The streamed OSC 1337 File= of a download (Parser's optional calls).
    bool oscHead(std::string_view head);
    void oscStreamData(std::string_view data)
    {
        downloadBase64(data);
    }
    void oscStreamEnd(bool complete)
    {
        endDownload(complete);
    }
    void parse(std::string_view bytes);
    /// A download begins (downloadBegin()), and ends one under way.
    void beginDownload(std::string_view nameBase64, std::size_t size, bool multipart);
    void downloadBase64(std::string_view base64);
    void failDownload();
    void endDownload(bool complete);

    // Operations.
    Cursor& cursor() noexcept
    {
        return m_active->cursor;
    }
    std::uint32_t acquireFill();
    void releaseFill(std::uint32_t id);

    void index();
    void reverseIndex();
    void carriageReturn();
    void lineFeed();
    void backspace();
    void horizontalTab(int count);
    void resetTabStops(); ///< a stop every 8 columns (RIS, DECST8C)
    void backTab(int count);
    void setCursor(int row, int col);
    void moveCursorRelative(int dx, int dy);
    /// @p selective: DECSED/DECSEL, which spare DEC-protected cells.
    void eraseDisplay(int mode, bool selective = false);
    /// The whole active screen was erased (ED 2, DECCOLM): the output of a
    /// running command goes on from its top.
    void outputScreenErased();
    void eraseLine(int mode, bool selective = false);
    void eraseSpan(Row& row, int x0, int x1, std::uint32_t fill, bool selective);
    void eraseWholeRow(Row& row, std::uint32_t fill, bool selective);
    bool spares(bool selective) const noexcept;
    void setProtection(bool on, bool iso);
    /// @p stream: a stream extent (DECSACE), whose start column may lie right of its end.
    bool rectFromParams(const Params& params, int first, int& top, int& left, int& bottom, int& right,
                        bool stream = false) const;
    void fillRect(const Params& params);
    void eraseRect(const Params& params, bool selective);
    void copyRect(const Params& params);
    void insertLines(int n);
    void deleteLines(int n);
    void insertChars(int n);
    void deleteChars(int n);
    void eraseChars(int n);
    void scrollUp(int n);
    void scrollDown(int n);
    void unscroll(int n);
    /// Scrolls the active screen's region @p r by @p n rows (up when @p up),
    /// and moves what is anchored to the rows that moved with them.
    void scrollRegion(const Region& r, int n, bool up, bool intoHistory = false);
    /// Moves the images, shell marks and command regions of the active
    /// screen that @p scroll moved, drops those that left it, and tells the
    /// host. @p drop: the rows leave the screen (unscroll), with their images.
    void moveAnchors(const RegionScroll& scroll, bool drop);
    void repeatLast(int n);
    void repeatInserting(char32_t cp, int n);
    void setTopBottomMargins(int top, int bottom);
    void setLeftRightMargins(int left, int right);
    void saveCursor();
    void restoreCursor();
    void setAltScreen(bool on, bool saveRestoreCursor, bool clear);
    void setSynchronizedOutput(bool on);
    void fullReset();
    void decaln();
    void insertColumns(int n);
    void deleteColumns(int n);
    void backIndex();
    void forwardIndex();
    void reportDeviceAttributes();
    void softReset();
    void sixel(const Params& params, std::string_view data);
    void reportPresentationState(int which);
    void changeRectAttributes(const Params& params, bool reverse);
    void reportTheme(bool force);
    void reportVisibility();
    void reportSize();
    bool backgroundIsDark() const noexcept;
    void textSizing(std::string_view args);
    void placeMulticell(char32_t cp, std::u32string_view extra, const MulticellParams& params);
    void setLineSize(LineSize size);
    /// Keeps the cursor in the left half of a double-width line.
    void clampToLine();
    int lineRight(int right) const;
    /// The last column text written at @p x on @p row can reach: the right
    /// margin (or the page edge right of it), within a double-width line's
    /// visible half.
    int rightEdge(const Row& row, int x) const;
    /// Writes the cluster at @p x again at @p width (1 or 2), keeping its
    /// text and style: VS15, VS16 and the characters that join a cluster
    /// change a cell's width.
    void setClusterWidth(Row& row, int x, int width);
    /// IRM shifts the line only from a column between the left and right
    /// margins, as ICH (xterm). Outside them a character overwrites.
    bool insertsAt(int x) const
    {
        return m_modes.insert && x >= m_margins.left && x <= m_margins.right;
    }
    void vt52Dispatch(std::uint8_t final);
    void reverseWrapStep();
    void setColumnMode(bool wide);
    void saveDecModes(const Params& params);
    void restoreDecModes(const Params& params);

    void selectGraphicRendition(const Params& params);
    void setMode(const Params& params, bool priv, bool on);
    void setDecMode(int mode, bool on);
    void setMouseFormat(MouseFormat format, bool on);
    int decModeState(int mode) const;
    int ansiModeState(int mode) const;
    void reportMode(const Params& params, bool priv);
    void reportRectChecksum(const Params& params);
    void deviceStatusReport(const Params& params, bool priv);
    void windowOp(const Params& params);
    void setCursorStyle(int ps);

    void oscColor(int which, std::string_view spec, bool bel);
    void oscColorControl(std::string_view args, bool bel);
    void pushColors(int slot);
    void popColors(int slot);
    void oscPalette(std::string_view args, bool bel);
    void reply(std::string_view bytes);
    void touch() noexcept
    {
        ++m_generation;
        ++m_textGeneration;
    }
    /// A change of the images alone (textGeneration()).
    void touchImages() noexcept
    {
        ++m_generation;
    }

    ITerminalHost& m_host;
    TerminalOptions m_options;
    Parser<Terminal> m_parser;

    std::unique_ptr<Screen> m_primary;
    std::unique_ptr<Screen> m_alternate;
    Screen* m_active;

    Modes m_modes;
    /// DECSCL conformance level, 1 (VT100) to 5 (VT500).
    int m_conformance = 5;
    /// Which erases honour protected cells: the last of DECSCA (DEC) and
    /// SPA (ISO) to protect something decides.
    enum class Protection : std::uint8_t {
        Off,
        Dec,
        Iso
    };
    Protection m_protection = Protection::Off;
    int m_attributeChangeExtent = 0; ///< DECSACE: whether DECCARA/DECRARA cover a stream or a rectangle
    std::unordered_map<int, bool> m_savedDecModes; ///< XTSAVE
    /// XTSAVE without modes (kitty): the modes without side effects, with
    /// IRM and LNM.
    std::vector<std::pair<int, bool>> m_savedQuietModes;
    bool m_savedInsert = false;
    bool m_savedNewline = false;
    bool m_haveSavedQuietModes = false;
    void setExtraCursors(const Params&);
    ExtraCursorColor m_extraCursorColor, m_extraCursorTextColor;
    std::map<std::pair<int, int>, int> m_extraCursors; ///< (row, column), protocol shape
    CursorShape m_cursorShape = CursorShape::Block;
    Region m_margins;
    std::vector<bool> m_tabStops;
    Charset m_charsets[4] = {};
    int m_gl = 0;
    int m_singleShift = 0; ///< SS2/SS3: G2 or G3 for the next character only
    /// VT52 ESC Y: the row and column bytes still to come (2, 1, 0).
    int m_vt52Address = 0;
    int m_vt52Row = 0;

    std::array<Rgb, 256> m_palette{};
    Rgb m_defaultFg;
    Rgb m_defaultBg;
    Rgb m_cursorColor;
    Rgb m_selectionFg;
    Rgb m_selectionBg;
    bool m_hasSelectionFg = false;
    bool m_hasSelectionBg = false;
    bool m_visible = true;

    /// OSC 133 positions on the primary screen, as stable row ids.
    struct Mark
    {
        std::uint64_t row = 0;
        int col = 0;
        bool valid = false;
    };
    /// Oldest first. A deque: the oldest goes at each new one once there
    /// are MaxSemanticRegions.
    std::deque<SemanticRegion> m_semanticRegions;
    /// At least the largest start or end row in m_semanticRegions. A region
    /// scroll whose top row is past it can move or drop none of them, so a
    /// line feed at a margin need not walk them all.
    std::uint64_t m_semanticRegionsLastRow = 0;
    std::uint64_t m_nextSemanticId = 1;
    /// The new region's id, 0 on the alternate screen.
    std::uint64_t beginSemanticRegion(SemanticZoneKind kind);
    void closeSemanticRegion();
    Mark m_inputStart; ///< B: where the command is typed
    Mark m_outputStart; ///< C
    Mark m_outputEnd; ///< D
    bool m_commandRunning = false;
    Mark cursorMark() const;
    std::string textBetween(const Mark& from, const Mark& to, std::size_t maxBytes = 1024 * 1024,
                            bool* truncated = nullptr) const;
    /// @p trimmed: the caller trims the line feeds at the end, so blank rows
    /// that the limit left out do not count as cut. @p toCursor: @p to is
    /// the cursor, and the blanks before it on its row stay.
    std::string textBetween(const Mark& from, const Mark& to, std::size_t maxBytes, bool* truncated,
                            const TextFormat& format, bool trimmed = false, bool toCursor = false) const;
    /// The text of the rows @p first to @p last (absolute indices of
    /// @p scr), from column @p firstCol of the first to @p lastCol of the
    /// last. @p trimmed and @p toCursor: as textBetween().
    std::string textOfRows(const Screen& scr, long long first, int firstCol, long long last, int lastCol,
                           std::size_t maxBytes, bool* truncated, const TextFormat& format, bool trimmed,
                           bool toCursor = false) const;
    /// The text of the rows of @p scr from absolute index @p top, a screen
    /// high, without the line feeds at its end.
    std::string screenText(const Screen& scr, std::size_t top, std::size_t maxBytes, bool* truncated,
                           const TextFormat& format) const;
    /// The escape sequences of TextFormat::cursor.
    std::string cursorText() const;
    /// The DECSCUSR number of the cursor's shape and blink.
    int cursorStyleNumber() const noexcept;
    /// The command that runs ended: with @p exitCode from its D, or -1 for
    /// none (a D without one, the next prompt).
    void finishCommand(int exitCode);
    /// A secondary prompt (OSC 133 A;k=s or P;k=s, OSC 633 F): the shell
    /// waits for the rest of the command line.
    void continuationPrompt();
    /// A new prompt (A, N, or a P that starts one): the marks since the
    /// last prompt count from here, and what programs reported is over.
    void backAtPrompt();
    /// A prompt mark (OSC 133 A or P, OSC 633 A) after a command, after a
    /// D, or as the first: else the shell draws the open one again. N is
    /// always new.
    bool promptIsNew() const noexcept
    {
        return !m_shellMarked || m_commandSincePrompt || m_endSincePrompt;
    }
    int m_reportedDark = -1; ///< the theme mode last reported (mode 2031)
    bool m_hasCursorColor = false;

    struct ProtocolColors
    {
        bool cursorDynamic = false, selectionFgDynamic = false, selectionBgDynamic = false;
        bool cursorTextSet = false;
        std::optional<Rgb> cursorText, bell;
        std::array<std::optional<TransparentColor>, 8> transparent;
    } m_protocolColors;

    /// XTPUSHCOLORS / kitty's OSC 30001: saved palettes and dynamic colours.
    struct SavedColors
    {
        std::array<Rgb, 256> palette;
        Rgb foreground;
        Rgb background;
        Rgb cursor;
        bool hasCursor;
        Rgb selectionFg, selectionBg;
        bool hasSelectionFg, hasSelectionBg;
        ProtocolColors protocol;
    };
    /// xterm's model: ten slots, and a level that plain pushes and pops move.
    /// A push or pop with a slot number stores or restores that slot only.
    static constexpr std::size_t MaxColorStack = 10;
    std::array<std::optional<SavedColors>, MaxColorStack> m_colorSlots;
    std::size_t m_colorLevel = 0;
    void clearColorStack();

    /// Shell integration (OSC 133): what the cursor is in, and whether the
    /// shell repaints its prompt after a resize (redraw=0 opts out).
    enum class SemanticZone : std::uint8_t {
        Output,
        Prompt,
        Input
    };
    SemanticZone m_semanticZone = SemanticZone::Output;
    bool m_shellRedrawsPrompt = true;
    bool m_promptRedrawPending = false;
    /// How a click on the command line reaches the shell (OSC 133 A
    /// click_events), and whether its cursor keys are kitty's special key.
    enum class PromptClicks : std::uint8_t {
        Keys,
        Absolute,
        Relative
    };
    PromptClicks m_promptClicks = PromptClicks::Keys;
    bool m_promptSpecialKey = false;
    /// Where the secondary (PS2) prompt started (OSC 133 A;k=s), for the y of
    /// click_events=2. Invalid until a shell sends one after its prompt.
    Mark m_secondaryPrompt;
    /// The shell shows a secondary prompt (shellState()): also on the
    /// alternate screen, and after the row of m_secondaryPrompt went.
    bool m_continuation = false;
    /// The marks that move with their rows, in a fixed order.
    std::array<Mark*, 4> marks() noexcept
    {
        return {&m_inputStart, &m_outputStart, &m_outputEnd, &m_secondaryPrompt};
    }
    std::array<const Mark*, 4> marks() const noexcept
    {
        return {&m_inputStart, &m_outputStart, &m_outputEnd, &m_secondaryPrompt};
    }
    std::uint64_t m_synchronizedOutputSerial = 0;
    /// The command line a shell reported (133 cmdline, 633 E) for the next C.
    std::optional<std::string> m_explicitCommand;
    ShellContexts m_contexts;
    /// An iTerm2 MultipartFile under way: for an image, its arguments and
    /// its data so far. A download streams to the host (m_download).
    bool m_iterm2Receiving = false;
    std::string m_iterm2Args;
    std::string m_iterm2Data;
    /// A new prompt (133 A or N, 633 A, after a C) came with no FilePart
    /// since: a second one ends the file.
    bool m_iterm2PromptSincePart = false;
    /// An iTerm2 download under way, streamed to the host.
    struct Download
    {
        bool active = false;
        bool waiting = false; ///< for answerDownload(): the input is held
        bool refused = false; ///< its data goes nowhere
        bool multipart = false; ///< MultipartFile, not a streamed File=
        std::int64_t size = -1; ///< declared, or -1
        std::uint64_t written = 0;
        std::string base64; ///< characters of an unfinished group of four
    };
    Download m_download;
    /// programExited() came: a download head after it asks the host nothing.
    bool m_programExited = false;
    /// Input that came while the terminal held it.
    std::string m_heldInput;
    /// A command started (C) since the last prompt mark: the next one is a
    /// new prompt, not the shell drawing the same one again. For an iTerm2
    /// file, a D only closes the command that a C opened, so it adds nothing.
    bool m_commandSincePrompt = false;
    /// A D came since the last prompt mark: the shell ended a command, or
    /// an empty line, and the next prompt is a new one.
    bool m_endSincePrompt = false;
    /// The shell marked a prompt since the last reset.
    bool m_shellMarked = false;
    std::optional<int> m_lastExitCode;
    std::uint64_t m_lastPromptId = 0;
    /// The regions of the open prompt and of the running command's output,
    /// 0 for none: a prompt drawn again reopens its region, and D gives its
    /// code to the output, whatever region a program's marks opened since.
    std::uint64_t m_promptRegionId = 0;
    std::uint64_t m_outputRegionId = 0;
    /// Rows of the primary screen that got other text with the same ids:
    /// unscrolls and erases of the whole screen (textEpoch()).
    std::uint64_t m_rowRenewals = 0;
    /// The writes to cells that no Screen call makes (contentGeneration()).
    std::uint64_t m_contentWrites = 0;
    /// The shell marks set on rows (Row::promptStart), which
    /// contentGeneration() leaves out. With it, they are all that changes a
    /// row: StateWriter hashes the rows only when one of the two changed.
    std::uint64_t m_rowMarks = 0;
    /// What contentGeneration() saw last, and its value.
    struct ContentState
    {
        std::uint64_t writes = 0;
        std::uint64_t primary = 0;
        std::uint64_t alternate = 0;
        bool altScreen = false;
        int primaryX = 0, primaryY = 0, alternateX = 0, alternateY = 0;
        bool primaryWrap = false, alternateWrap = false;
        std::size_t primaryView = 0;
        bool operator==(const ContentState&) const = default;
    };
    ContentState contentState() const noexcept;
    mutable ContentState m_contentSeen;
    mutable std::uint64_t m_contentGeneration = 0;
    void endITerm2Multipart();
    void semanticPrompt(std::string_view args);
    void vscodeShellIntegration(std::string_view args);
    void iterm2(std::string_view args, bool bel);
    /// Shows or downloads an iTerm2 file: @p args as given with File=, @p base64 its data.
    void iterm2File(std::string_view args, std::string_view base64);
    void setWorkingDirectory(std::string_view path);
    std::optional<std::size_t> redrawablePromptStart() const;

    std::string m_title;
    std::vector<std::string> m_titleStack;
    std::string m_cwd;

    int m_cellWidth = 0;
    int m_cellHeight = 0;

    // Grapheme clustering and REP: the last printed cell.
    Unicode::GraphemeSegmenter m_segmenter;
    char32_t m_lastPrinted = 0; ///< as the program sent it, for REP
    int m_lastX = -1;
    int m_lastY = -1;
    // Recently printed characters and their properties, by the low bits of
    // the codepoint. Text reuses few characters (a script's letters, block
    // and box drawing), and the property tables are too large to stay in the
    // cache while a screen of cells is written. Codepoint 0 never prints, so
    // it marks an empty entry.
    struct PropsEntry
    {
        char32_t cp = 0;
        Unicode::Props props;
    };
    std::array<PropsEntry, 256> m_propsCache{};
    const Unicode::Props& propsOf(char32_t cp) noexcept
    {
        PropsEntry& e = m_propsCache[cp & 0xFF];
        if (e.cp != cp) {
            e = {cp, Unicode::props(cp)};
        }
        return e.props;
    }

    // Images (kitty, sixel, iTerm2), one store per screen.
    GraphicsStore m_graphics[2];

    ProgramStatus m_programStatus;
    std::array<std::uint32_t, 1024> m_sixelPalette{}; ///< shared registers while mode 1070 is off
    bool m_sixelPaletteReady = false;
    NotificationAssembler m_notifications;
    ClipboardAssembler m_clipboard;

    // Kitty keyboard flag stacks, one per screen as the protocol requires.
    std::vector<std::uint8_t> m_kittyStack[2];
    std::vector<std::string> m_pointerStacks[2];
    std::string m_reportedPointerShape; ///< what the host last heard; empty is the default
    void pointerShape(std::string_view command, bool bel);
    void syncPointerShape();
    void kittyKeyboard(const Params& params, char marker);
    void syncKittyFlags();

    std::uint64_t m_generation = 0;
    std::uint64_t m_textGeneration = 0;
};

} // namespace AfterglowVt
