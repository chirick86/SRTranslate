#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <wx/dcbuffer.h>
#include <wx/dataview.h>
#include <wx/dir.h>
#include <wx/display.h>
#include <wx/fileconf.h>
#include <wx/filedlg.h>
#include <wx/filename.h>
#include <wx/generic/dirctrlg.h>
#include <wx/graphics.h>
#include <wx/hyperlink.h>
#include <wx/imaglist.h>
#include <wx/listbox.h>
#include <wx/popupwin.h>
#include <wx/process.h>
#include <wx/stdpaths.h>
#include <wx/textfile.h>
#include <wx/tokenzr.h>
#include <wx/wx.h>

#ifdef _WIN32
#include <dwmapi.h>
#include <windows.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "advapi32.lib")
#endif

struct FileEntry
{
    wxString path;
    wxString status = "In queue";
    // Runtime-only, not persisted: this file's own progress within the current run
    // (0..1), as reported by the script itself via a "PROGRESS: <0-100>" line -- see
    // ScriptProcess::DrainStream. Stays 0 for scripts that never print one; jumps
    // straight to 1 when the file finishes either way.
    double progress = 0.0;
};

// Sentinel-prefixed encoding for a file row's live block-translation progress (0..1) while its
// Status cell should show a progress bar instead of plain text -- see StatusCellRenderer below.
// A wxDataViewListCtrl cell only ever carries one wxVariant, so the fraction has to travel
// bundled into the same string that would otherwise just be the plain status text; '\x01' is a
// control character that can never occur in any of this app's plain status strings ("In
// queue"/"In progress"/"Complete"/"Failure"), so there's no ambiguity to guard against.
static wxString EncodeStatusCellValue(const FileEntry &entry)
{
    if (entry.status == "In progress")
    {
        return wxString::Format("\x01%.6f", entry.progress);
    }
    return entry.status;
}

static bool DecodeProgressCellValue(const wxString &text, double &fractionOut)
{
    if (!text.StartsWith("\x01"))
    {
        return false;
    }
    return text.Mid(1).ToCDouble(&fractionOut);
}

struct ScriptEntry
{
    wxString id;
    wxString displayName;
    wxString path;
    wxString dependenciesPath;
};

class MainFrame;

class FilesDropTarget : public wxFileDropTarget
{
public:
    explicit FilesDropTarget(MainFrame *frame) : m_frame(frame) {}

    bool OnDropFiles(wxCoord, wxCoord, const wxArrayString &filenames) override;

private:
    MainFrame *m_frame;
};

// Accepts both OS file drops (to add files) and the in-list row-reorder drag started by
// MainFrame's own wxDataViewCtrl (EnableDragSource); the two are told apart via
// MainFrame::IsReorderingFiles(), since only one drag can be in flight at a time.
class ListDropTarget : public wxDropTarget
{
public:
    explicit ListDropTarget(MainFrame *frame);

    wxDragResult OnEnter(wxCoord x, wxCoord y, wxDragResult defResult) override;
    wxDragResult OnDragOver(wxCoord x, wxCoord y, wxDragResult defResult) override;
    void OnLeave() override;
    wxDragResult OnData(wxCoord x, wxCoord y, wxDragResult defResult) override;

private:
    MainFrame *m_frame;
};

// Watches one launched script instance and reports completion back to MainFrame so the
// next queued file can start (sequential/parallel run modes) and its Status cell can update.
// Its stdout/stderr are redirected (see Redirect() below) so the child never gets a console
// of its own; MainFrame polls PumpOutput() on a timer to drain them into the console panel,
// tagging each line with m_label so concurrent runs (Parallel mode) stay distinguishable.
//
// Some bundled scripts were written to be double-clicked and end with an interactive
// "press Enter to continue" pause (Python's input(), etc.) for a real console the user
// could type into. Launched from here there's no one to press Enter, and since nothing
// ever writes to the child's stdin that read blocks forever. PumpOutput() detects a stalled,
// newline-less line sitting on stdout/stderr and feeds the child a blank line (see
// NudgeStalledInput()) so that pause resolves itself exactly as if the user hit Enter,
// without needing to touch the script. This only ever writes one byte at a time, well
// within any pipe's buffer, so it can never itself block.
class ScriptProcess : public wxProcess
{
public:
    ScriptProcess(MainFrame *frame, size_t fileIndex, wxString label)
        : m_frame(frame), m_fileIndex(fileIndex), m_label(std::move(label))
    {
        Redirect();
    }

    void OnTerminate(int pid, int status) override;

    // Set right after wxExecute() returns it -- wxProcess itself doesn't track the pid of
    // the process it was passed into, so this is the only place a caller can later find it
    // again (see MainFrame::OnStopScript, which needs it to kill the process on demand).
    void SetPid(long pid) { m_pid = pid; }
    long GetPid() const { return m_pid; }

    // Reads whatever is currently available from stdout/stderr without ever blocking,
    // buffering any trailing partial line (no '\n' yet) until it's completed on a later
    // call. Returns true if it read anything at all. Also nudges the child's stdin if a
    // partial line has sat unfinished for a few consecutive polls (see class comment).
    bool PumpOutput();

    // Emits whatever partial line is still buffered (no trailing '\n' arrived) as a final
    // line each, called once after the process has terminated so nothing is lost.
    void FlushRemaining();

private:
    // Drains one stream into its buffer without blocking, forwarding each completed line to
    // the console. Buffers raw bytes (not wxString) so a multi-byte UTF-8 sequence never gets
    // split and decoded a byte at a time; decoding happens once a full line is in hand. A lone
    // '\r' (no '\n' yet -- e.g. a tool overwriting its own status line) flushes the buffer too,
    // as a provisional update the console can still replace in place; `crPending` remembers
    // that across calls so a following '\n' that completes a normal "\r\n" ending doesn't get
    // treated as a second, blank line. Returns true if any bytes were read.
    bool DrainStream(wxInputStream *stream, std::string &buffer, bool &crPending, int &escState,
                     std::string &escParams, bool isError);

    // Minimal terminal-control support, so a script written for a real console doesn't spray
    // raw escape codes ("<ESC>[2K", "<ESC>[H", ...) and redraw copies into the console panel.
    // ESC sequences are never shown: "cursor home" (ESC[H / ESC[1;1H), "clear screen"
    // (ESC[2J / ESC[3J), "reset" (ESC c) and a form feed ('\f' -- what cmd's `cls` writes once
    // its output is redirected) all start a new "screen" for this process -- see
    // MainFrame::ResetConsoleScreen -- and every other sequence (colors, erase-line, cursor
    // show/hide, window title, ...) is silently dropped. Not a terminal emulator: arbitrary
    // cursor positioning isn't supported, it's just enough for status-screen style redraws.
    void ConsumeEscapeByte(char c, int &escState, std::string &escParams, std::string &buffer, bool &crPending,
                           bool isError);
    void BeginNewScreen(std::string &buffer, bool &crPending, bool isError);
    enum EscState
    {
        kEscNone = 0,
        kEscStart, // got ESC, waiting for the sequence type
        kEscCsi,   // inside ESC[ ... collecting parameter bytes until the final byte
        kEscOsc    // inside ESC] ... (e.g. window title), until BEL or ESC
    };

    // Writes a single blank line to the child's stdin; safe to call even if nothing is
    // actually waiting on it, since an unread byte in the pipe is harmless.
    void NudgeStalledInput();

    MainFrame *m_frame;
    size_t m_fileIndex;
    wxString m_label;
    long m_pid = 0;
    std::string m_stdoutBuffer;
    std::string m_stderrBuffer;
    bool m_stdoutCrPending = false;
    bool m_stderrCrPending = false;
    int m_stdoutEscState = kEscNone;
    int m_stderrEscState = kEscNone;
    std::string m_stdoutEscParams;
    std::string m_stderrEscParams;
    int m_stallPolls = 0;
    int m_nudgesSent = 0;

    static constexpr int kStallPollsBeforeNudge = 3;
    static constexpr int kMaxNudges = 50;
};

// Runs list_google_models.exe/list_openai_models.exe/list_custom_models.exe once to refresh one translator's Model
// dropdown after its API key changes (see MainFrame::MaybeRefreshModelsFor) -- a single quick
// network round-trip, not a batch file run over dropped files, so it skips ScriptProcess's
// queue/console/stall-nudge machinery, but NOT its periodic draining: a listing with enough
// models (Gemini's is long, one bulleted entry plus three detail lines each) fills the pipe's
// OS buffer well before the child exits, and an unread full pipe makes the child block on its
// own stdout write forever -- so PollOutput() below has to be called regularly by MainFrame
// (see StartModelListFetch/OnModelFetchPollTimer) for the same reason ScriptProcess is drained
// by a running timer instead of only once the child exits. m_apiKey is carried along only so
// MainFrame can tell a stale result (the key changed again before this fetch finished) from a
// current one.
class ModelListProcess : public wxProcess
{
public:
    ModelListProcess(MainFrame *frame, wxString translator, wxString apiKey)
        : m_frame(frame), m_translator(std::move(translator)), m_apiKey(std::move(apiKey))
    {
        Redirect();
    }

    // Non-blocking: drains whatever is currently sitting in stdout/stderr into the buffers
    // below, exactly like ScriptProcess::DrainStream, just without any line-by-line console
    // echo or progress-line parsing -- nothing needs to be seen until the whole thing is done.
    void PollOutput();

    void OnTerminate(int pid, int status) override;

private:
    MainFrame *m_frame;
    wxString m_translator;
    wxString m_apiKey;
    std::string m_stdoutBuffer;
    std::string m_stderrBuffer;
};

// Draws the file list's "Status" column: plain text for "In queue"/"Complete"/"Failure" (the
// same look wxDataViewTextRenderer would give, via the RenderText() helper), or a thin
// accent-colored progress bar spanning the whole cell while a file is "In progress" -- see
// EncodeStatusCellValue()/DecodeProgressCellValue() above for how the two are told apart in
// the single wxVariant a cell can carry. Deliberately much thinner (kBarHeight) and
// flat-colored than the toolbar's own AccentProgressBar, since a whole column of rows each
// showing a bold bar would be visually noisy.
class StatusCellRenderer : public wxDataViewCustomRenderer
{
public:
    StatusCellRenderer()
        : wxDataViewCustomRenderer(GetDefaultType(), wxDATAVIEW_CELL_INERT, wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL)
    {
    }

    void SetAccentColor(const wxColour &color) { m_accent = color; }
    void SetTrackColor(const wxColour &color) { m_track = color; }

    bool SetValue(const wxVariant &value) override
    {
        const wxString text = value.GetString();
        double fraction = 0.0;
        m_isProgress = DecodeProgressCellValue(text, fraction);
        if (m_isProgress)
        {
            m_fraction = fraction;
        }
        else
        {
            m_text = text;
        }
        return true;
    }

    bool GetValue(wxVariant &value) const override
    {
        value = m_isProgress ? wxString::Format("\x01%.6f", m_fraction) : m_text;
        return true;
    }

    bool Render(wxRect cell, wxDC *dc, int state) override
    {
        if (!m_isProgress)
        {
            // Forward the real state (selected/etc.) rather than hardcoding 0, so status text
            // still gets RenderText()'s usual contrast-appropriate color on a selected row.
            RenderText(m_text, 0, cell, dc, state);
            return true;
        }

        static constexpr int kBarHeight = 4;
        wxRect barRect = cell;
        barRect.SetHeight(kBarHeight);
        barRect.SetY(cell.GetY() + (cell.GetHeight() - kBarHeight) / 2);

        dc->SetPen(*wxTRANSPARENT_PEN);
        dc->SetBrush(wxBrush(m_track));
        dc->DrawRectangle(barRect);

        wxRect filledRect = barRect;
        filledRect.SetWidth(static_cast<int>(barRect.GetWidth() * m_fraction + 0.5));
        if (filledRect.GetWidth() > 0)
        {
            dc->SetBrush(wxBrush(m_accent));
            dc->DrawRectangle(filledRect);
        }
        return true;
    }

    wxSize GetSize() const override
    {
        return m_isProgress ? wxSize(60, 20) : GetTextExtent(m_text);
    }

private:
    bool m_isProgress = false;
    wxString m_text;
    double m_fraction = 0.0;
    wxColour m_accent = wxColour(45, 110, 220);
    wxColour m_track = wxColour(200, 200, 200);
};

// Purely decorative modern toggle: no wiring to any setting, just flips between
// true/false and shows the accent color when on.
class SwitchControl : public wxPanel
{
public:
    SwitchControl(wxWindow *parent, wxWindowID id, bool value = false)
        : wxPanel(parent, id, wxDefaultPosition, wxSize(60, 28)), m_value(value)
    {
        SetMinSize(wxSize(60, 28));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &SwitchControl::OnPaint, this);
        Bind(wxEVT_LEFT_UP, &SwitchControl::OnLeftUp, this);
    }

    void SetAccentColor(const wxColour &color)
    {
        m_accent = color;
        Refresh();
    }

private:
    bool m_value;
    wxColour m_accent = wxColour(55, 125, 220);

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();

        const int height = GetClientSize().GetHeight();
        const int top = (height - 18) / 2;
        const wxRect trackRect(2, top, 36, 18);

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc)
        {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetPen(wxPen(m_accent));
            gc->SetBrush(m_value ? wxBrush(m_accent) : *wxTRANSPARENT_BRUSH);
            gc->DrawRoundedRectangle(trackRect.GetX(), trackRect.GetY(), trackRect.GetWidth(), trackRect.GetHeight(), 9);

            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(m_value ? *wxWHITE_BRUSH : wxBrush(m_accent));
            const int knobX = m_value ? trackRect.GetRight() - 16 : trackRect.GetX() + 2;
            gc->DrawEllipse(knobX, top + 2, 14, 14);
        }
    }

    void OnLeftUp(wxMouseEvent &)
    {
        m_value = !m_value;
        Refresh();
    }
};

// Owner-drawn progress indicator that lives in the same toolbar slot the stretch
// spacer used to occupy (between the run button and the right-hand icon buttons),
// growing/shrinking with it as the window is resized. Paints nothing at all while
// inactive, so it looks exactly like the old blank spacer until a run starts.
class AccentProgressBar : public wxPanel
{
public:
    AccentProgressBar(wxWindow *parent, wxWindowID id)
        : wxPanel(parent, id, wxDefaultPosition, wxSize(-1, 8))
    {
        SetMinSize(wxSize(20, 8));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &AccentProgressBar::OnPaint, this);
    }

    void SetAccentColor(const wxColour &color)
    {
        m_accent = color;
        Refresh();
    }

    void SetTrackColor(const wxColour &color)
    {
        m_track = color;
        Refresh();
    }

    // fraction is clamped to [0, 1]; has no visible effect unless SetActive(true).
    void SetProgress(double fraction)
    {
        m_progress = std::clamp(fraction, 0.0, 1.0);
        Refresh();
    }

    // Toggles the bar between invisible (matches the old stretch spacer) and drawn.
    void SetActive(bool active)
    {
        if (m_active == active)
        {
            return;
        }
        m_active = active;
        if (!active)
        {
            m_progress = 0.0;
        }
        Refresh();
    }

private:
    wxColour m_accent = wxColour(55, 125, 220);
    wxColour m_track = wxColour(200, 200, 200);
    double m_progress = 0.0;
    bool m_active = false;

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();
        if (!m_active)
        {
            return;
        }

        const wxSize size = GetClientSize();
        if (size.GetWidth() <= 0 || size.GetHeight() <= 0)
        {
            return;
        }

        const int height = std::min(size.GetHeight(), 8);
        const int top = (size.GetHeight() - height) / 2;
        const int radius = height / 2;

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (!gc)
        {
            return;
        }
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(m_track));
        gc->DrawRoundedRectangle(0, top, size.GetWidth(), height, radius);

        const int fillWidth = static_cast<int>(std::lround(size.GetWidth() * m_progress));
        if (fillWidth > 0)
        {
            gc->SetBrush(wxBrush(m_accent));
            gc->DrawRoundedRectangle(0, top, std::max(fillWidth, height), height, radius);
        }
    }
};

// Thin draggable strip letting the user resize an adjacent docked panel by hand.
// wxSplitterWindow doesn't fit here -- the settings/console panels slide open and closed
// with a timer-stepped animation (see OnSettingsAnimation/OnConsoleAnimation), which a
// splitter's own sash/pane model isn't built around -- so this is a minimal hand-rolled
// sash instead, in the same spirit as the other owner-drawn controls in this file.
class ResizeSash : public wxPanel
{
public:
    // vertical=true: a vertical strip, dragged left/right, for resizing a width.
    // vertical=false: a horizontal strip, dragged up/down, for resizing a height.
    ResizeSash(wxWindow *parent, wxWindowID id, bool vertical)
        : wxPanel(parent, id, wxDefaultPosition, vertical ? wxSize(8, -1) : wxSize(-1, 8)),
          m_vertical(vertical)
    {
        SetMinSize(vertical ? wxSize(8, -1) : wxSize(-1, 8));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        // Starts inactive to match the panel it resizes starting closed -- no resize cursor,
        // no drawn line, not draggable. SetActive(true) (called when the owning panel opens)
        // is what switches the cursor on; see the comment there for why.
        Bind(wxEVT_PAINT, &ResizeSash::OnPaint, this);
        Bind(wxEVT_LEFT_DOWN, &ResizeSash::OnLeftDown, this);
        Bind(wxEVT_LEFT_UP, &ResizeSash::OnLeftUp, this);
        Bind(wxEVT_MOTION, &ResizeSash::OnMotion, this);
        Bind(wxEVT_ENTER_WINDOW, &ResizeSash::OnEnter, this);
        Bind(wxEVT_LEAVE_WINDOW, &ResizeSash::OnLeave, this);
        Bind(wxEVT_MOUSE_CAPTURE_LOST, &ResizeSash::OnCaptureLost, this);
    }

    void SetAccentColor(const wxColour &color)
    {
        m_accent = color;
        Refresh();
    }

    void SetTrackColor(const wxColour &color)
    {
        m_track = color;
        Refresh();
    }

    // Toggled by the owner alongside its panel's open/closed state (not its animated
    // width/height, which passes through every value including partial ones). Inactive
    // means fully inert: no drawn line -- blends into the background exactly like the
    // collapsed panel next to it -- no resize cursor, and clicks fall through instead of
    // starting a drag. Without this, the sash kept its own fixed 8px hit-test strip and
    // cursor override even while the panel it resizes was fully collapsed to 0, so the
    // mouse would "catch" on an invisible border with nothing behind it to resize.
    void SetActive(bool active)
    {
        if (m_active == active)
        {
            return;
        }
        m_active = active;
        if (active)
        {
            SetCursor(wxCursor(m_vertical ? wxCURSOR_SIZEWE : wxCURSOR_SIZENS));
        }
        else
        {
            StopDragging();
            m_hover = false;
            SetCursor(wxNullCursor);
        }
        Refresh();
    }

    // Fires on every mouse move while dragging, with the delta in screen pixels since the
    // last call (positive = right for a vertical sash, down for a horizontal one). The
    // owner decides how that maps to a panel size; this control has no size opinion at all.
    std::function<void(int)> OnDrag;

private:
    bool m_vertical;
    bool m_active = false;
    bool m_dragging = false;
    bool m_hover = false;
    wxPoint m_dragLastScreen;
    wxColour m_accent = wxColour(55, 125, 220);
    wxColour m_track = wxColour(200, 200, 200);

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();
        if (!m_active)
        {
            return;
        }

        const wxSize size = GetClientSize();
        dc.SetPen(wxPen((m_hover || m_dragging) ? m_accent : m_track));
        if (m_vertical)
        {
            const int x = size.GetWidth() / 2;
            dc.DrawLine(x, 0, x, size.GetHeight());
        }
        else
        {
            const int y = size.GetHeight() / 2;
            dc.DrawLine(0, y, size.GetWidth(), y);
        }
    }

    void OnEnter(wxMouseEvent &)
    {
        m_hover = true;
        Refresh();
    }

    void OnLeave(wxMouseEvent &)
    {
        m_hover = false;
        Refresh();
    }

    void OnLeftDown(wxMouseEvent &event)
    {
        if (!m_active)
        {
            return;
        }
        m_dragging = true;
        m_dragLastScreen = ClientToScreen(event.GetPosition());
        CaptureMouse();
        Refresh();
    }

    void OnMotion(wxMouseEvent &event)
    {
        if (!m_dragging)
        {
            return;
        }
        const wxPoint current = ClientToScreen(event.GetPosition());
        const int delta = m_vertical ? (current.x - m_dragLastScreen.x) : (current.y - m_dragLastScreen.y);
        m_dragLastScreen = current;
        if (delta != 0 && OnDrag)
        {
            OnDrag(delta);
        }
    }

    void OnLeftUp(wxMouseEvent &)
    {
        StopDragging();
    }

    void OnCaptureLost(wxMouseCaptureLostEvent &)
    {
        m_dragging = false;
        Refresh();
    }

    void StopDragging()
    {
        if (!m_dragging)
        {
            return;
        }
        m_dragging = false;
        if (HasCapture())
        {
            ReleaseMouse();
        }
        Refresh();
    }
};

// Stands in for the file list whenever it's empty: a dashed accent-colored "drop zone"
// badge hinting at drag-and-drop, with a click-to-browse alternative for anyone who'd
// rather not drag. A genuinely embedded, sizer-managed element -- the owner puts this in
// the *same* m_layoutSizer slot m_filesList occupies and toggles which of the two is shown
// (see UpdateEmptyListHint), rather than overlaying a separate window on top of the list.
// Two earlier attempts at overlaying got this wrong: a plain child of the list itself was
// never actually composited (wxDataViewListCtrl owns its own internal header/scrolling-area
// children and doesn't render arbitrary others on top); a `wxSTAY_ON_TOP` floating frame
// painted correctly but, being a genuinely separate top-level window, didn't track the main
// window being dragged and stayed on top of the file dialog it was supposed to open. Being
// an ordinary sizer-managed sibling instead means it moves/resizes/z-orders exactly like
// every other control in the window, because it *is* one -- no special-casing needed for
// any of that. Painted to match the file list's own "surface" background color (pushed in
// via SetBackgroundMatch) rather than left genuinely unpainted: a GDI-buffered
// wxBG_STYLE_PAINT window has no free "see the real desktop/parent behind me" transparency
// to fall back on -- an actually-empty Clear() just leaves the offscreen bitmap's
// uninitialized content on screen (black or white noise, tried and reverted). Matching the
// color by hand is what makes it *look* like a transparent cutout onto the list beneath.
class EmptyListHint : public wxPanel
{
public:
    EmptyListHint(wxWindow *parent, wxWindowID id)
        : wxPanel(parent, id)
    {
        SetMinSize(wxSize(kBadgeWidth, kBadgeHeight));
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &EmptyListHint::OnPaint, this);
        Bind(wxEVT_LEFT_UP, &EmptyListHint::OnLeftUp, this);
        Bind(wxEVT_MOTION, &EmptyListHint::OnMotion, this);
        Bind(wxEVT_LEAVE_WINDOW, &EmptyListHint::OnLeave, this);
    }

    void SetAccentColor(const wxColour &color)
    {
        m_accent = color;
        Refresh();
    }

    // The file list's own "surface" background color -- matching it by hand is what makes
    // this look like a transparent cutout rather than a mismatched box (see class comment).
    void SetBackgroundMatch(const wxColour &color)
    {
        m_backgroundMatch = color;
        Refresh();
    }

    // Fired on click inside the badge -- the owner opens its usual "add files" dialog.
    std::function<void()> OnActivate;

private:
    static constexpr int kBadgeWidth = 220;
    static constexpr int kBadgeHeight = 118;

    wxColour m_accent = wxColour(55, 125, 220);
    wxColour m_backgroundMatch = wxColour(255, 255, 255);
    bool m_hover = false;
    wxRect m_badgeRect;

    // Where the (fixed-size) badge sits within this (sizer-sized, therefore variable)
    // panel: centered horizontally, two list-row-heights below the top -- wxDataViewListCtrl
    // has no public row-height getter, so this approximates one row as char height plus the
    // cell padding real rows render with, since there's no actual row to measure while the
    // list is empty.
    wxRect ComputeBadgeRect() const
    {
        const wxSize size = GetClientSize();
        const int rowHeight = GetCharHeight() + 10;
        const int x = std::max(0, (size.GetWidth() - kBadgeWidth) / 2);
        const int y = rowHeight * 2;
        return wxRect(x, y, kBadgeWidth, kBadgeHeight);
    }

    void OnPaint(wxPaintEvent &)
    {
        m_badgeRect = ComputeBadgeRect();

        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(m_backgroundMatch));
        dc.Clear();

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (!gc)
        {
            return;
        }
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        gc->Translate(m_badgeRect.GetX(), m_badgeRect.GetY());

        const double centerX = kBadgeWidth / 2.0;

        // Dashed rounded-rect drop zone border; a faint accent wash fills it on hover so the
        // "clickable" affordance is obvious even though the whole thing is plain-drawn.
        wxGraphicsPenInfo penInfo(m_accent, 1.6);
        penInfo.Style(wxPENSTYLE_SHORT_DASH);
        gc->SetPen(gc->CreatePen(penInfo));
        gc->SetBrush(m_hover ? wxBrush(wxColour(m_accent.Red(), m_accent.Green(), m_accent.Blue(), 22))
                              : *wxTRANSPARENT_BRUSH);
        gc->DrawRoundedRectangle(1, 1, kBadgeWidth - 2, kBadgeHeight - 2, 12);

        // Small "file with a plus" glyph, entirely line-drawn -- no bitmap asset needed.
        const double iconW = 26;
        const double iconH = 32;
        const double iconX = centerX - iconW / 2;
        const double iconTop = 14;
        const double fold = 8;
        gc->SetPen(wxPen(m_accent, 1.6));
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        wxGraphicsPath path = gc->CreatePath();
        path.MoveToPoint(iconX, iconTop);
        path.AddLineToPoint(iconX + iconW - fold, iconTop);
        path.AddLineToPoint(iconX + iconW, iconTop + fold);
        path.AddLineToPoint(iconX + iconW, iconTop + iconH);
        path.AddLineToPoint(iconX, iconTop + iconH);
        path.AddLineToPoint(iconX, iconTop);
        path.CloseSubpath();
        gc->StrokePath(path);
        gc->StrokeLine(iconX + iconW - fold, iconTop, iconX + iconW - fold, iconTop + fold);
        gc->StrokeLine(iconX + iconW - fold, iconTop + fold, iconX + iconW, iconTop + fold);

        const double plusCx = iconX + iconW / 2;
        const double plusCy = iconTop + iconH * 0.6;
        const double plusR = 6;
        gc->StrokeLine(plusCx - plusR, plusCy, plusCx + plusR, plusCy);
        gc->StrokeLine(plusCx, plusCy - plusR, plusCx, plusCy + plusR);

        // Three lines of text, centered.
        const wxFont plainFont(wxFontInfo(9).FaceName(GetFont().GetFaceName()));
        const wxFont boldFont(wxFontInfo(9).FaceName(GetFont().GetFaceName()).Bold());

        double textY = iconTop + iconH + 10;
        gc->SetFont(plainFont, m_accent);
        DrawCenteredText(gc.get(), "Drag & drop files", centerX, textY);
        textY += 16;
        DrawCenteredText(gc.get(), "or", centerX, textY);
        textY += 16;
        gc->SetFont(boldFont, m_accent);
        DrawCenteredText(gc.get(), "click here to add", centerX, textY);
    }

    static void DrawCenteredText(wxGraphicsContext *gc, const wxString &text, double centerX, double y)
    {
        double width = 0;
        double height = 0;
        gc->GetTextExtent(text, &width, &height);
        gc->DrawText(text, centerX - width / 2, y);
    }

    void OnMotion(wxMouseEvent &event)
    {
        const bool overBadge = m_badgeRect.Contains(event.GetPosition());
        SetCursor(wxCursor(overBadge ? wxCURSOR_HAND : wxCURSOR_ARROW));
        if (overBadge != m_hover)
        {
            m_hover = overBadge;
            Refresh();
        }
    }

    void OnLeave(wxMouseEvent &)
    {
        if (m_hover)
        {
            m_hover = false;
            Refresh();
        }
    }

    void OnLeftUp(wxMouseEvent &event)
    {
        if (m_badgeRect.Contains(event.GetPosition()) && OnActivate)
        {
            OnActivate();
        }
    }
};

// Owner-drawn checkbox so the check mark can use the accent color and a box a
// few pixels larger than the native control.
class AccentCheckBox : public wxPanel
{
public:
    AccentCheckBox(wxWindow *parent, wxWindowID id, const wxString &label, bool value = false)
        : wxPanel(parent, id), m_label(label), m_value(value)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        const wxSize textSize = GetTextExtent(label);
        SetMinSize(wxSize(kBoxSize + 8 + textSize.GetWidth(), std::max(kBoxSize, textSize.GetHeight()) + 6));
        Bind(wxEVT_PAINT, &AccentCheckBox::OnPaint, this);
        Bind(wxEVT_LEFT_UP, &AccentCheckBox::OnLeftUp, this);
    }

    bool GetValue() const
    {
        return m_value;
    }

    void SetValue(bool value)
    {
        m_value = value;
        Refresh();
    }

    void SetAccentColor(const wxColour &color)
    {
        m_accent = color;
        Refresh();
    }

private:
    static constexpr int kBoxSize = 17;

    wxString m_label;
    bool m_value;
    wxColour m_accent = wxColour(55, 125, 220);

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();

        const int height = GetClientSize().GetHeight();
        const int top = (height - kBoxSize) / 2;
        const wxRect box(0, top, kBoxSize, kBoxSize);

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc)
        {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            if (m_value)
            {
                gc->SetPen(wxPen(m_accent));
                gc->SetBrush(wxBrush(m_accent));
                gc->DrawRoundedRectangle(box.GetX(), box.GetY(), box.GetWidth(), box.GetHeight(), 3);

                gc->SetPen(wxPen(*wxWHITE, 2));
                gc->StrokeLine(box.GetX() + 3, top + kBoxSize / 2, box.GetX() + kBoxSize / 2 - 1, top + kBoxSize - 5);
                gc->StrokeLine(box.GetX() + kBoxSize / 2 - 1, top + kBoxSize - 5, box.GetX() + kBoxSize - 3, top + 3);
            }
            else
            {
                gc->SetPen(wxPen(m_accent));
                gc->SetBrush(*wxTRANSPARENT_BRUSH);
                gc->DrawRoundedRectangle(box.GetX(), box.GetY(), box.GetWidth(), box.GetHeight(), 3);
            }
        }

        dc.SetTextForeground(GetForegroundColour());
        dc.DrawText(m_label, kBoxSize + 8, (height - dc.GetCharHeight()) / 2);
    }

    void OnLeftUp(wxMouseEvent &)
    {
        m_value = !m_value;
        Refresh();
        wxCommandEvent event(wxEVT_CHECKBOX, GetId());
        event.SetEventObject(this);
        event.SetInt(m_value ? 1 : 0);
        ProcessWindowEvent(event);
    }
};

// Owner-drawn radio button matching AccentCheckBox's look; grouping/exclusivity
// is handled by the owner (these aren't part of a native wxRadioButton group).
class AccentRadioButton : public wxPanel
{
public:
    AccentRadioButton(wxWindow *parent, wxWindowID id, const wxString &label, bool value = false)
        : wxPanel(parent, id), m_label(label), m_value(value)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        const wxSize textSize = GetTextExtent(label);
        SetMinSize(wxSize(kCircleSize + 8 + textSize.GetWidth(), std::max(kCircleSize, textSize.GetHeight()) + 6));
        Bind(wxEVT_PAINT, &AccentRadioButton::OnPaint, this);
        Bind(wxEVT_LEFT_UP, &AccentRadioButton::OnLeftUp, this);
    }

    bool GetValue() const
    {
        return m_value;
    }

    void SetValue(bool value)
    {
        m_value = value;
        Refresh();
    }

    void SetAccentColor(const wxColour &color)
    {
        m_accent = color;
        Refresh();
    }

private:
    static constexpr int kCircleSize = 17;
    static constexpr int kRingThickness = 2;
    static constexpr int kInnerGap = 3;

    wxString m_label;
    bool m_value;
    wxColour m_accent = wxColour(55, 125, 220);

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();

        const int height = GetClientSize().GetHeight();
        // kCircleSize must stay odd so the ring has a single well-defined center pixel;
        // the rect uses kCircleSize itself (not radius*2) so the drawn diameter matches it exactly.
        const int radius = kCircleSize / 2;
        const int top = (height - kCircleSize) / 2;
        const wxPoint center(radius, top + radius);

        // The ring is drawn as one filled disc plus a background-colored "hole" (a donut),
        // rather than a stroked circle, so its thickness never depends on pen alignment.
        // wxGraphicsContext antialiases the disc/hole boundary, giving a smooth ring edge.
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc)
        {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(m_accent));
            gc->DrawEllipse(center.x - radius, center.y - radius, kCircleSize, kCircleSize);

            const int holeDiameter = kCircleSize - 2 * kRingThickness;
            const int holeRadius = holeDiameter / 2;
            gc->SetBrush(wxBrush(background));
            gc->DrawEllipse(center.x - holeRadius, center.y - holeRadius, holeDiameter, holeDiameter);

            if (m_value)
            {
                // Deflating by an even total (2 * kInnerGap) keeps the dot's diameter odd too,
                // so it stays perfectly concentric with the ring's center pixel.
                const int dotDiameter = holeDiameter - 2 * kInnerGap;
                const int dotRadius = dotDiameter / 2;
                gc->SetBrush(wxBrush(m_accent));
                gc->DrawEllipse(center.x - dotRadius, center.y - dotRadius, dotDiameter, dotDiameter);
            }
        }

        dc.SetTextForeground(GetForegroundColour());
        dc.DrawText(m_label, kCircleSize + 8, (height - dc.GetCharHeight()) / 2);
    }

    void OnLeftUp(wxMouseEvent &)
    {
        if (m_value)
        {
            return;
        }
        m_value = true;
        Refresh();
        wxCommandEvent event(wxEVT_RADIOBUTTON, GetId());
        event.SetEventObject(this);
        ProcessWindowEvent(event);
    }
};

// Owner-drawn push button replacing wxButton so corners can be anti-aliased via
// wxGraphicsContext. Native wxButton corners were rounded with SetWindowRgn, a hard
// pixel-level window clip with no antialiasing support on Win32.
// Two visual modes, matching the two looks the app used natively:
//  - filled: accent-colored background, white label (primary actions like "Run Script").
//  - icon: no fill, an accent/hover-colored glyph only (the Fluent icon buttons).
class AccentButton : public wxControl
{
public:
    AccentButton(wxWindow *parent, wxWindowID id, const wxString &label,
                 const wxPoint &pos = wxDefaultPosition, const wxSize &size = wxDefaultSize,
                 bool iconMode = false)
        : wxControl(parent, id, pos, size, wxBORDER_NONE), m_label(label), m_iconMode(iconMode)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &AccentButton::OnPaint, this);
        Bind(wxEVT_LEFT_DOWN, &AccentButton::OnLeftDown, this);
        Bind(wxEVT_LEFT_UP, &AccentButton::OnLeftUp, this);
        Bind(wxEVT_ENTER_WINDOW, &AccentButton::OnEnter, this);
        Bind(wxEVT_LEAVE_WINDOW, &AccentButton::OnLeave, this);
        Bind(wxEVT_MOUSE_CAPTURE_LOST, &AccentButton::OnCaptureLost, this);
    }

    void SetRoundCorners(bool round)
    {
        m_roundCorners = round;
        Refresh();
    }

    void SetAccentColor(const wxColour &accent)
    {
        m_accent = accent;
        Refresh();
    }

    void SetHoverColor(const wxColour &hover)
    {
        m_hover = hover;
        Refresh();
    }

private:
    wxString m_label;
    bool m_iconMode;
    bool m_roundCorners = true;
    bool m_hovered = false;
    bool m_pressed = false;
    wxColour m_accent = wxColour(45, 110, 220);
    wxColour m_hover = wxColour(90, 150, 230);

    wxSize DoGetBestSize() const override
    {
        wxClientDC dc(const_cast<AccentButton *>(this));
        dc.SetFont(GetFont());
        const wxSize textSize = dc.GetTextExtent(m_label);
        return wxSize(textSize.GetWidth() + 32, std::max(textSize.GetHeight() + 16, 30));
    }

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();

        const wxSize size = GetClientSize();
        const double radius = m_roundCorners ? 6.0 : 0.0;

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc && !m_iconMode)
        {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            const wxColour fill = m_hovered ? m_hover : m_accent;
            gc->SetPen(*wxTRANSPARENT_PEN);
            gc->SetBrush(wxBrush(fill));
            gc->DrawRoundedRectangle(0, 0, size.GetWidth(), size.GetHeight(), radius);
        }

        const wxColour textColor = m_iconMode ? (m_hovered ? m_hover : m_accent) : *wxWHITE;
        dc.SetTextForeground(textColor);
        dc.SetFont(GetFont());
        const wxSize textSize = dc.GetTextExtent(m_label);
        dc.DrawText(m_label, (size.GetWidth() - textSize.GetWidth()) / 2, (size.GetHeight() - textSize.GetHeight()) / 2);
    }

    void OnLeftDown(wxMouseEvent &event)
    {
        m_pressed = true;
        CaptureMouse();
        Refresh();
        event.Skip();
    }

    void OnLeftUp(wxMouseEvent &event)
    {
        if (HasCapture())
        {
            ReleaseMouse();
        }
        const bool wasPressed = m_pressed;
        m_pressed = false;
        Refresh();
        if (wasPressed && GetClientRect().Contains(event.GetPosition()))
        {
            wxCommandEvent clickEvent(wxEVT_BUTTON, GetId());
            clickEvent.SetEventObject(this);
            ProcessWindowEvent(clickEvent);
        }
        event.Skip();
    }

    void OnEnter(wxMouseEvent &event)
    {
        m_hovered = true;
        Refresh();
        event.Skip();
    }

    void OnLeave(wxMouseEvent &event)
    {
        m_hovered = false;
        Refresh();
        event.Skip();
    }

    void OnCaptureLost(wxMouseCaptureLostEvent &)
    {
        m_pressed = false;
        Refresh();
    }
};

// Dropdown list popup shared by AccentComboBox instances. Kept separate from
// AccentComboBox so selection reporting is by item string, not by index - the index
// space differs between the full choice list and a filtered view.
class ComboDropdownPopup : public wxPopupTransientWindow
{
public:
    explicit ComboDropdownPopup(wxWindow *parent)
        : wxPopupTransientWindow(parent, wxBORDER_SIMPLE)
    {
        // wxBORDER_NONE: the popup already draws its own wxBORDER_SIMPLE outline, and the
        // listbox's default (sunken) border ate a few extra client pixels that the height
        // calc in ShowItems() didn't account for, leaving just enough of a shortfall that
        // Windows added a vertical scrollbar and auto-scrolled by one row on hover
        // (OnListMotion's SetSelection), revealing a blank trailing row.
        m_listBox = new wxListBox(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, 0, nullptr,
                                   wxLB_SINGLE | wxBORDER_NONE);
        auto *sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(m_listBox, 1, wxEXPAND);
        SetSizer(sizer);
        // wxEVT_LISTBOX (selection-changed) is unreliable inside a wxPopupTransientWindow
        // on MSW - clicks landed but never fired the event. Resolve the click by
        // coordinate instead; this is also how wx's own combo popup (wxVListBoxComboPopup)
        // handles it internally rather than trusting the selection event.
        m_listBox->Bind(wxEVT_LEFT_UP, &ComboDropdownPopup::OnListLeftUp, this);
        m_listBox->Bind(wxEVT_KEY_DOWN, &ComboDropdownPopup::OnKeyDown, this);
        // Native wxListBox only highlights the committed selection, not a hovered row;
        // reuse the same highlight to track the mouse, since the actual choice is still
        // resolved by coordinate on click (OnListLeftUp), not by this "selection".
        m_listBox->Bind(wxEVT_MOTION, &ComboDropdownPopup::OnListMotion, this);
#ifdef _WIN32
        // Plain WM_MOUSEWHEEL routing gets lost for a listbox hosted in this popup;
        // drive the native listbox's scroll position directly.
        m_listBox->Bind(wxEVT_MOUSEWHEEL, &ComboDropdownPopup::OnListMouseWheel, this);
#endif
    }

    std::function<void(const wxString &)> OnItemChosen;

    void ShowItems(const wxArrayString &items, int selection, const wxPoint &screenPos, int width, int belowHeight)
    {
        m_listBox->Set(items);
        if (!items.empty())
        {
            m_listBox->SetSelection(selection >= 0 && selection < static_cast<int>(items.size()) ? selection : 0);
        }

        // GetCharHeight() + a guessed padding rarely matches the native listbox's real
        // per-item pixel height, so the popup ended up taller than its rows and showed
        // blank trailing space. LB_GETITEMHEIGHT is the actual row height Windows uses.
        HWND listHandle = static_cast<HWND>(m_listBox->GetHandle());
        const int rowHeight = listHandle != nullptr
                                  ? static_cast<int>(::SendMessageW(listHandle, LB_GETITEMHEIGHT, 0, 0))
                                  : m_listBox->GetCharHeight() + 8;
        const int visibleRows = std::clamp<int>(static_cast<int>(items.size()), 1, 8);
        // Use the popup's actual border thickness rather than a guessed constant, so the
        // window is exactly tall enough for its rows - no leftover sliver that Windows
        // would otherwise turn into a spurious scrollbar (see wxBORDER_NONE note above).
        const int verticalOverhead = GetWindowBorderSize().GetHeight() * 2;
        SetSize(wxSize(width, rowHeight * visibleRows + verticalOverhead));
        Position(screenPos, wxSize(0, belowHeight));
        Popup();
        m_listBox->SetFocus();
    }

private:
    wxListBox *m_listBox;

    void OnListLeftUp(wxMouseEvent &event)
    {
        const int index = m_listBox->HitTest(event.GetPosition());
        if (index != wxNOT_FOUND && OnItemChosen)
        {
            OnItemChosen(m_listBox->GetString(static_cast<unsigned int>(index)));
        }
        Dismiss();
        event.Skip();
    }

    void OnListMotion(wxMouseEvent &event)
    {
        const int index = m_listBox->HitTest(event.GetPosition());
        if (index != wxNOT_FOUND && index != m_listBox->GetSelection())
        {
            m_listBox->SetSelection(index);
        }
        event.Skip();
    }

#ifdef _WIN32
    void OnListMouseWheel(wxMouseEvent &event)
    {
        HWND handle = static_cast<HWND>(m_listBox->GetHandle());
        if (handle != nullptr && event.GetWheelDelta() != 0)
        {
            const int topIndex = static_cast<int>(::SendMessageW(handle, LB_GETTOPINDEX, 0, 0));
            const int notches = event.GetWheelRotation() / event.GetWheelDelta();
            const int newTop = std::max(0, topIndex - notches * 3);
            ::SendMessageW(handle, LB_SETTOPINDEX, static_cast<WPARAM>(newTop), 0);
        }
    }
#endif

    void OnKeyDown(wxKeyEvent &event)
    {
        if (event.GetKeyCode() == WXK_ESCAPE)
        {
            Dismiss();
            return;
        }
        if (event.GetKeyCode() == WXK_RETURN || event.GetKeyCode() == WXK_NUMPAD_ENTER)
        {
            const int selection = m_listBox->GetSelection();
            if (selection != wxNOT_FOUND && OnItemChosen)
            {
                OnItemChosen(m_listBox->GetString(static_cast<unsigned int>(selection)));
            }
            Dismiss();
            return;
        }
        event.Skip();
    }
};

// Owner-drawn combo box replacing wxComboBox. On MSW the native combo's border is
// painted inside wxComboCtrl's own OnPaintEvent using UxTheme calls that a derived
// class cannot override, so smooth rounded corners require a fully custom control:
// the closed box (text + arrow) is drawn here with wxGraphicsContext, and the dropdown
// list is a wxListBox inside a wxPopupTransientWindow (ComboDropdownPopup).
// Read-only mode (m_readOnly = true) has no embedded text control: the whole box opens
// the dropdown. Editable mode embeds a borderless wxTextCtrl for the text; only the
// arrow zone opens the dropdown by click, and typing filters the list live.
class AccentComboBox : public wxControl
{
public:
    AccentComboBox(wxWindow *parent, wxWindowID id, const wxArrayString &choices, const wxString &value,
                   bool readOnly, const wxSize &size = wxDefaultSize)
        : wxControl(parent, id, wxDefaultPosition, size, wxBORDER_NONE), m_choices(choices), m_readOnly(readOnly)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);

        m_popup = new ComboDropdownPopup(this);
        m_popup->OnItemChosen = [this](const wxString &chosen)
        { ChooseValue(chosen); };

        if (m_readOnly)
        {
            m_value = value;
        }
        else
        {
            m_text = new wxTextCtrl(this, wxID_ANY, value, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
            m_text->Bind(wxEVT_TEXT, &AccentComboBox::OnTextChanged, this);
            m_text->Bind(wxEVT_SET_FOCUS, &AccentComboBox::OnChildFocusChanged, this);
            m_text->Bind(wxEVT_KILL_FOCUS, &AccentComboBox::OnChildFocusChanged, this);
        }

        Bind(wxEVT_PAINT, &AccentComboBox::OnPaint, this);
        Bind(wxEVT_SIZE, &AccentComboBox::OnSize, this);
        Bind(wxEVT_LEFT_UP, &AccentComboBox::OnLeftUp, this);
        Bind(wxEVT_SET_FOCUS, &AccentComboBox::OnChildFocusChanged, this);
        Bind(wxEVT_KILL_FOCUS, &AccentComboBox::OnChildFocusChanged, this);
        if (m_readOnly)
        {
            Bind(wxEVT_KEY_DOWN, &AccentComboBox::OnKeyDown, this);
        }
    }

    void SetRoundCorners(bool round)
    {
        m_roundCorners = round;
        Refresh();
    }

    void SetAccentColor(const wxColour &accent)
    {
        m_accent = accent;
        Refresh();
    }

    bool SetBackgroundColour(const wxColour &colour) override
    {
        wxControl::SetBackgroundColour(colour);
        if (m_text != nullptr)
        {
            m_text->SetBackgroundColour(colour);
        }
        return true;
    }

    bool SetForegroundColour(const wxColour &colour) override
    {
        wxControl::SetForegroundColour(colour);
        if (m_text != nullptr)
        {
            m_text->SetForegroundColour(colour);
        }
        return true;
    }

    void Clear()
    {
        m_choices.Clear();
        SetValue(wxString());
    }

    void Append(const wxString &item)
    {
        m_choices.Add(item);
    }

    int FindString(const wxString &value) const
    {
        return m_choices.Index(value);
    }

    void SetSelection(int index)
    {
        if (index >= 0 && index < static_cast<int>(m_choices.size()))
        {
            SetValue(m_choices[static_cast<size_t>(index)]);
        }
    }

    int GetSelection() const
    {
        return m_choices.Index(GetValue());
    }

    wxString GetValue() const
    {
        return m_readOnly ? m_value : m_text->GetValue();
    }

    void SetValue(const wxString &value)
    {
        if (m_readOnly)
        {
            m_value = value;
            Refresh();
        }
        else
        {
            m_text->ChangeValue(value);
        }
    }

    void AutoComplete(const wxArrayString &choices)
    {
        m_choices = choices;
    }

    // Lets external code react once an edit is committed (focus leaves the control) in
    // addition to wxEVT_COMBOBOX (fired only from ChooseValue() -- picking an item from the
    // dropdown, see below): an editable combo's typed-but-never-picked-from-the-list value
    // would otherwise never be reported at all. Harmless to bind on a read-only combo too --
    // ChooseValue() there always ends in a blur anyway, just a redundant notification. Stacks
    // alongside the focus-repaint handler(s) already bound to the same event(s) in the
    // constructor; wx calls every handler bound to a given event on a window, not just the
    // first.
    void BindKillFocus(const std::function<void()> &handler)
    {
        if (m_text != nullptr)
        {
            m_text->Bind(wxEVT_KILL_FOCUS, [handler](wxFocusEvent &event) {
                event.Skip();
                handler();
            });
        }
        Bind(wxEVT_KILL_FOCUS, [handler](wxFocusEvent &event) {
            event.Skip();
            handler();
        });
    }

private:
    static constexpr int kArrowZoneWidth = 24;
    static constexpr int kTextPadding = 8;

    wxArrayString m_choices;
    bool m_readOnly;
    wxString m_value;
    wxTextCtrl *m_text = nullptr;
    ComboDropdownPopup *m_popup;
    bool m_roundCorners = true;
    wxColour m_accent = wxColour(45, 110, 220);

    wxSize DoGetBestSize() const override
    {
        int width = 120;
        wxClientDC dc(const_cast<AccentComboBox *>(this));
        dc.SetFont(GetFont());
        for (const auto &choice : m_choices)
        {
            width = std::max(width, dc.GetTextExtent(choice).GetWidth() + kArrowZoneWidth + 2 * kTextPadding);
        }
        return wxSize(width, 30);
    }

    bool HasFocusInside() const
    {
        const wxWindow *focused = wxWindow::FindFocus();
        return focused == this || (m_text != nullptr && focused == m_text);
    }

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();

        const wxSize size = GetClientSize();
        const double radius = m_roundCorners ? 6.0 : 0.0;
        const bool focused = HasFocusInside();

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc)
        {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetBrush(wxBrush(GetBackgroundColour()));
            gc->SetPen(wxPen(focused ? m_accent : wxColour(128, 128, 128, 90), 1));
            gc->DrawRoundedRectangle(0.5, 0.5, size.GetWidth() - 1, size.GetHeight() - 1, radius);

            const double arrowCenterX = size.GetWidth() - kArrowZoneWidth / 2.0;
            const double arrowCenterY = size.GetHeight() / 2.0;
            wxGraphicsPath path = gc->CreatePath();
            path.MoveToPoint(arrowCenterX - 4, arrowCenterY - 2);
            path.AddLineToPoint(arrowCenterX, arrowCenterY + 3);
            path.AddLineToPoint(arrowCenterX + 4, arrowCenterY - 2);
            gc->SetPen(wxPen(m_accent, 1.6));
            gc->StrokePath(path);
        }

        if (m_readOnly)
        {
            dc.SetTextForeground(GetForegroundColour());
            dc.SetFont(GetFont());
            const int maxTextWidth = std::max(0, size.GetWidth() - kArrowZoneWidth - 2 * kTextPadding);
            dc.SetClippingRegion(wxRect(kTextPadding, 0, maxTextWidth, size.GetHeight()));
            const wxCoord textHeight = dc.GetCharHeight();
            dc.DrawText(m_value, kTextPadding, (size.GetHeight() - textHeight) / 2);
            dc.DestroyClippingRegion();
        }
    }

    void OnSize(wxSizeEvent &event)
    {
        if (m_text != nullptr)
        {
            const wxSize size = GetClientSize();
            const int textHeight = m_text->GetBestSize().GetHeight();
            const int y = std::max(0, (size.GetHeight() - textHeight) / 2);
            const int width = std::max(0, size.GetWidth() - kArrowZoneWidth - kTextPadding);
            m_text->SetSize(kTextPadding, y, width, textHeight);
        }
        event.Skip();
    }

    void OnLeftUp(wxMouseEvent &event)
    {
        if (m_readOnly)
        {
            ToggleDropdown(false);
        }
        else if (event.GetPosition().x >= GetClientSize().GetWidth() - kArrowZoneWidth)
        {
            ToggleDropdown(false);
        }
        else
        {
            SetFocus();
        }
        event.Skip();
    }

    void OnKeyDown(wxKeyEvent &event)
    {
        const int key = event.GetKeyCode();
        if (key == WXK_SPACE || key == WXK_RETURN || key == WXK_DOWN || key == WXK_UP)
        {
            ToggleDropdown(false);
            return;
        }
        event.Skip();
    }

    void OnTextChanged(wxCommandEvent &event)
    {
        OpenOrRefreshDropdown(true);
        event.Skip();
    }

    void OnChildFocusChanged(wxFocusEvent &event)
    {
        Refresh();
        event.Skip();
    }

    // wxString::Lower() folds case via the CRT's towlower(), which respects the C
    // runtime locale - never set by this app (no setlocale/wxLocale), so it silently
    // leaves non-ASCII letters (e.g. Cyrillic) unchanged under the default "C" locale.
    // CharLowerW folds using the user's Windows locale regardless of the CRT setting.
    static wxString CaseFold(const wxString &text)
    {
        std::wstring buffer(text.wc_str());
        if (!buffer.empty())
        {
            ::CharLowerW(&buffer[0]);
        }
        return wxString(buffer);
    }

    wxArrayString BuildVisibleItems(bool applyTextFilter) const
    {
        if (m_readOnly || !applyTextFilter || m_text->GetValue().empty())
        {
            return m_choices;
        }

        wxArrayString filtered;
        const wxString needle = CaseFold(m_text->GetValue());
        for (const auto &choice : m_choices)
        {
            if (CaseFold(choice).Find(needle) != wxNOT_FOUND)
            {
                filtered.Add(choice);
            }
        }
        return filtered;
    }

    void ToggleDropdown(bool applyTextFilter)
    {
        if (m_popup->IsShown())
        {
            m_popup->Dismiss();
            return;
        }
        OpenOrRefreshDropdown(applyTextFilter);
    }

    void OpenOrRefreshDropdown(bool applyTextFilter)
    {
        const wxArrayString items = BuildVisibleItems(applyTextFilter);
        if (items.empty())
        {
            if (m_popup->IsShown())
            {
                m_popup->Dismiss();
            }
            return;
        }

        const int selection = items.Index(GetValue());
        const wxPoint screenPos = ClientToScreen(wxPoint(0, 0));
        m_popup->ShowItems(items, selection, screenPos, GetSize().GetWidth(), GetSize().GetHeight());
    }

    void ChooseValue(const wxString &value)
    {
        SetValue(value);
        SetFocus();
        Refresh();

        wxCommandEvent event(wxEVT_COMBOBOX, GetId());
        event.SetEventObject(this);
        event.SetString(value);
        ProcessWindowEvent(event);
    }
};

// Wraps a native wxTextCtrl with the same hand-painted border AccentComboBox uses for its own
// editable text (border color: accent when focused, a subtle gray otherwise), so a plain input
// field actually reads as an input field. Without this, the only visual cue was the field's
// background color being a shade off from the settings panel behind it -- a difference dark
// theme's darker palette makes out fine, but that's nearly invisible in light theme (an
// off-white field against an off-white panel), leaving the field looking unbounded.
class AccentTextCtrl : public wxControl
{
public:
    AccentTextCtrl(wxWindow *parent, wxWindowID id, const wxString &value = wxString(), long style = 0)
        : wxControl(parent, id, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);

        // Alignment isn't forced here -- pass wxTE_CENTER/wxTE_RIGHT explicitly for that; the
        // wxTextCtrl default (no alignment flag) is left, matching AccentComboBox's text.
        m_text = new wxTextCtrl(this, wxID_ANY, value, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | style);
        m_text->Bind(wxEVT_SET_FOCUS, &AccentTextCtrl::OnChildFocusChanged, this);
        m_text->Bind(wxEVT_KILL_FOCUS, &AccentTextCtrl::OnChildFocusChanged, this);

        Bind(wxEVT_PAINT, &AccentTextCtrl::OnPaint, this);
        Bind(wxEVT_SIZE, &AccentTextCtrl::OnSize, this);
    }

    void SetRoundCorners(bool round)
    {
        m_roundCorners = round;
        Refresh();
    }

    void SetAccentColor(const wxColour &accent)
    {
        m_accent = accent;
        Refresh();
    }

    bool SetBackgroundColour(const wxColour &colour) override
    {
        wxControl::SetBackgroundColour(colour);
        if (m_text != nullptr)
        {
            m_text->SetBackgroundColour(colour);
        }
        return true;
    }

    bool SetForegroundColour(const wxColour &colour) override
    {
        wxControl::SetForegroundColour(colour);
        if (m_text != nullptr)
        {
            m_text->SetForegroundColour(colour);
        }
        return true;
    }

    wxString GetValue() const { return m_text->GetValue(); }
    void SetValue(const wxString &value) { m_text->SetValue(value); }
    void ChangeValue(const wxString &value) { m_text->ChangeValue(value); }

    // Lets external code react once an edit is actually committed (focus leaves the field)
    // instead of re-checking on every keystroke -- e.g. SRTranslate re-fetches its Model
    // dropdown only once an API key edit is done, not per character typed. Stacks alongside
    // the focus-repaint handler already bound to the same event in the constructor above;
    // wx calls every handler bound to a given event on a window, not just the first.
    void BindKillFocus(const std::function<void()> &handler)
    {
        m_text->Bind(wxEVT_KILL_FOCUS, [handler](wxFocusEvent &event) {
            event.Skip();
            handler();
        });
    }

private:
    static constexpr int kTextPadding = 4;

    wxTextCtrl *m_text = nullptr;
    bool m_roundCorners = true;
    wxColour m_accent = wxColour(45, 110, 220);

    wxSize DoGetBestSize() const override
    {
        const wxSize textSize = m_text != nullptr ? m_text->GetBestSize() : wxSize(100, 20);
        return wxSize(textSize.GetWidth() + 2 * kTextPadding, 30);
    }

    bool HasFocusInside() const
    {
        const wxWindow *focused = wxWindow::FindFocus();
        return focused == this || focused == m_text;
    }

    void OnChildFocusChanged(wxFocusEvent &event)
    {
        event.Skip();
        Refresh();
    }

    void OnPaint(wxPaintEvent &)
    {
        wxAutoBufferedPaintDC dc(this);
        const wxColour background = GetParent()->GetBackgroundColour();
        dc.SetBackground(wxBrush(background));
        dc.Clear();

        const wxSize size = GetClientSize();
        const double radius = m_roundCorners ? 6.0 : 0.0;
        const bool focused = HasFocusInside();

        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        if (gc)
        {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetBrush(wxBrush(GetBackgroundColour()));
            gc->SetPen(wxPen(focused ? m_accent : wxColour(128, 128, 128, 90), 1));
            gc->DrawRoundedRectangle(0.5, 0.5, size.GetWidth() - 1, size.GetHeight() - 1, radius);
        }
    }

    void OnSize(wxSizeEvent &event)
    {
        if (m_text != nullptr)
        {
            const wxSize size = GetClientSize();
            const int width = std::max(0, size.GetWidth() - 2 * kTextPadding);
            if (m_text->IsMultiLine())
            {
                // Multiline (e.g. SRTranslate's prompt box): fill the whole painted frame
                // instead of centering one line's worth of height inside it.
                m_text->SetSize(kTextPadding, kTextPadding, width, std::max(0, size.GetHeight() - 2 * kTextPadding));
            }
            else
            {
                const int textHeight = m_text->GetBestSize().GetHeight();
                const int y = std::max(0, (size.GetHeight() - textHeight) / 2);
                m_text->SetSize(kTextPadding, y, width, textHeight);
            }
        }
        event.Skip();
    }
};

// App version, yy.m.d (e.g. 26.9.29 = 2026-09-29) -- bumped by hand on every meaningful
// change, shown next to the author credit in the settings drawer footer (see BuildUi()).
static constexpr const char *kAppVersion = "26.12.9";

// Default for the editable (role) part of the translation prompt -- [PROMPT]/prompt in
// settings.ini, restored by the drawer's Reset button. Keep in sync with DEFAULT_PROMPT in
// SRTranslate.py, which falls back to the same text when the key is missing. The technical,
// non-editable part (line-count/line-break-marker rules) stays hardcoded in each Python translator.
static constexpr const char *kDefaultPrompt =
    "You are a professional subtitle translator. Translate faithfully without censoring.";

class MainFrame : public wxFrame
{
public:
    // Window title is just the running exe's own base name (e.g. "SRTranslate" for
    // SRTranslate.exe) -- same derivation FindScriptsRoot() uses for <name> below, so the
    // title always matches whichever project this .cpp was built as, with no manual edit
    // needed per project.
    MainFrame()
        : wxFrame(nullptr, wxID_ANY, wxFileName(wxStandardPaths::Get().GetExecutablePath()).GetName(),
                  wxDefaultPosition, wxSize(900, 560)),
          m_settingsTimer(this), m_consoleAnimTimer(this), m_consolePollTimer(this), m_modelFetchPollTimer(this)
    {
        SetIcon(wxICON(IDI_APPICON));

        // wx 3.3.0/3.3.1 enabled WS_EX_COMPOSITED (native window compositing) by default,
        // which incidentally gave every custom-painted overlapping/animated child window
        // (the settings drawer and console panel, slid open/closed by
        // OnSettingsAnimation/OnConsoleAnimation via a 15ms SetMinSize()+Layout() timer)
        // ghost-free redraw for free. Upstream reverted that default in 3.3.2 (it broke
        // wxDataViewCtrl redraw speed and caused high CPU with wxNotebook -- see
        // https://github.com/wxWidgets/wxWidgets/pull/25808) so it's opt-in now.
        // SetDoubleBuffered(true) is the sanctioned per-window replacement -- confirmed by
        // reading wx's own src/msw/window.cpp: it's a one-line WS_EX_COMPOSITED toggle on
        // this window's HWND. Trade-off: this re-enables it frame-wide (including under
        // m_filesList, a wxDataViewListCtrl), so if this app's file list ever needs to
        // handle very large batches, watch for the redraw slowdown the revert fixed and
        // consider narrowing this to just m_settingsPanel/m_consolePanel instead.
        SetDoubleBuffered(true);

        ConfigurePortableToolsEnvironment();
        ConfigurePortablePowerShellModuleEnvironment();
        BuildUi();
        DiscoverScripts();
        LoadSettings();
        // Guarantees settings.ini exists on disk after the very first launch, even if the user
        // never touches a setting before hitting Run -- otherwise OnRunScript() would launch
        // SRTranslate.py with no ini file at all, and generate_default_config() over there
        // writes its own (differently-defaulted, GEMINI-first) config instead of the GOOGLE
        // default this form just loaded/showed, silently swapping the agent the user sees in
        // the UI for a translator that then fails outright with no API key configured.
        SaveSettings();
        RefreshList();

        SetDropTarget(new FilesDropTarget(this));
        m_filesList->SetDropTarget(new ListDropTarget(this));
        m_filesList->EnableDragSource(wxDF_UNICODETEXT);
        m_filesList->Bind(wxEVT_DATAVIEW_ITEM_BEGIN_DRAG, &MainFrame::OnFilesListBeginDrag, this);

        Bind(wxEVT_CLOSE_WINDOW, &MainFrame::OnClose, this);
        Bind(wxEVT_TIMER, &MainFrame::OnSettingsAnimation, this, m_settingsTimer.GetId());
        Bind(wxEVT_TIMER, &MainFrame::OnConsoleAnimation, this, m_consoleAnimTimer.GetId());
        Bind(wxEVT_TIMER, &MainFrame::OnConsolePollTimer, this, m_consolePollTimer.GetId());
        Bind(wxEVT_TIMER, &MainFrame::OnModelFetchPollTimer, this, m_modelFetchPollTimer.GetId());
        Bind(wxEVT_SHOW, &MainFrame::OnMainFrameShow, this);
        Bind(wxEVT_LEFT_UP, &MainFrame::OnFrameLeftUpSafety, this);
    }

    void AddFiles(const wxArrayString &filePaths)
    {
        for (const auto &filePath : filePaths)
        {
            if (filePath.empty())
            {
                continue;
            }

            // Explorer lets a folder be dropped/browsed just like a file -- add what's
            // directly inside it instead of the folder path itself, which nothing downstream
            // could actually run a script against.
            if (wxDirExists(filePath))
            {
                AddFilesFromDirectory(filePath);
                continue;
            }

            AddSingleFile(filePath);
        }
        RefreshList();
    }

    // Adds only the files sitting directly inside dirPath -- subfolders are skipped rather
    // than descended into, so dropping a folder that itself contains subfolders never pulls
    // in more than what's immediately inside the one folder that was dropped.
    void AddFilesFromDirectory(const wxString &dirPath)
    {
        wxDir dir(dirPath);
        if (!dir.IsOpened())
        {
            return;
        }

        wxString fileName;
        for (bool found = dir.GetFirst(&fileName, wxEmptyString, wxDIR_FILES); found; found = dir.GetNext(&fileName))
        {
            AddSingleFile(wxFileName(dirPath, fileName).GetFullPath());
        }
    }

    void AddSingleFile(const wxString &filePath)
    {
        const bool alreadyExists = std::any_of(m_files.begin(), m_files.end(), [&](const FileEntry &e)
                                               { return e.path.CmpNoCase(filePath) == 0; });

        if (!alreadyExists)
        {
            m_files.push_back({filePath, "default"});
        }
    }

    // Called by ScriptProcess::OnTerminate when a launched script instance exits.
    void OnScriptProcessFinished(ScriptProcess *process, size_t fileIndex, int exitStatus)
    {
        // Belt-and-suspenders: FlushRemaining() already closes out any line this process left
        // open, but clear the identity here too so a dangling/reused pointer can never compare
        // equal to a future process's m_consoleOpenLineOwner check after `delete this` below.
        if (m_consoleOpenLineOwner == process)
        {
            m_consoleOpenLineOwner = nullptr;
        }
        // Its lines stay in the console, but must never match a later process that happens
        // to be allocated at the same address.
        m_consoleScreen.erase(process);
        for (auto &line : m_consoleLines)
        {
            if (line.owner == process)
            {
                line.owner = nullptr;
            }
        }

        m_activeProcesses.erase(std::remove(m_activeProcesses.begin(), m_activeProcesses.end(), process),
                                m_activeProcesses.end());
        if (m_activeProcesses.empty())
        {
            m_consolePollTimer.Stop();
        }

        if (fileIndex < m_files.size())
        {
            m_files[fileIndex].status = exitStatus == 0 ? "Complete" : "Failure";
            m_files[fileIndex].progress = 1.0;
        }

        if (m_activeRunCount > 0)
        {
            --m_activeRunCount;
        }

        UpdateRunProgress();

        RefreshList();
        FillRunSlots();
    }

    // Convenience form for callers with no ScriptProcess of their own (e.g. ModelListProcess
    // status messages) -- always a plain, final line; never replaces anything in place, but
    // does close out whatever line *was* open, exactly like any other final line would.
    void AppendConsoleLine(const wxString &label, const wxString &line, bool isError = false)
    {
        AppendConsoleLine(nullptr, label, line, isError, /*provisional=*/false);
    }

    // Called from ScriptProcess::DrainStream/FlushRemaining (a different class, so this needs
    // to stay public) to forward one line of a running script's stdout/stderr into the console
    // panel. `provisional` marks a line that arrived without a trailing '\n' yet -- a '\r'-only
    // status update, the way a tool like ffmpeg overwrites its own progress line in a real
    // console -- so instead of appending a new console entry on every update, it overwrites the
    // last one in place, as long as that's still genuinely the last thing written (nothing else
    // was appended since, e.g. by another concurrently running process). A non-provisional
    // (final, real '\n') line always closes out whatever was open, so the next update -- even
    // from the very same process -- starts a fresh line, just like a real terminal committing a
    // line to scrollback.
    void AppendConsoleLine(ScriptProcess *owner, const wxString &label, const wxString &line, bool isError,
                            bool provisional)
    {
        const wxString text = "[" + label + "]" + (isError ? " ! " : " ") + line;

        const bool canReplace = owner != nullptr && m_consoleOpenLineOwner == owner &&
                                 m_consoleOpenLineIsError == isError &&
                                 m_consoleOpenLineEnd == m_consoleText->GetLastPosition();

        if (canReplace)
        {
            m_consoleText->Replace(m_consoleOpenLineStart, m_consoleOpenLineEnd - 1, text);
            if (!m_consoleLines.empty())
            {
                m_consoleLines.back().length = static_cast<long>(text.length()) + 1;
            }
        }
        else
        {
            m_consoleOpenLineStart = m_consoleText->GetLastPosition();
            m_consoleText->AppendText(text + "\n");
            const auto screen = owner != nullptr ? m_consoleScreen.find(owner) : m_consoleScreen.end();
            m_consoleLines.push_back({static_cast<long>(text.length()) + 1, owner,
                                      screen != m_consoleScreen.end() ? screen->second : 0u});
        }

        if (provisional)
        {
            m_consoleOpenLineOwner = owner;
            m_consoleOpenLineIsError = isError;
            m_consoleOpenLineEnd = m_consoleText->GetLastPosition();
        }
        else
        {
            m_consoleOpenLineOwner = nullptr;
        }
        TrimConsoleHistory();
    }

    // Called by ScriptProcess when its output asks for a fresh screen (cursor home / clear
    // screen / form feed -- see ScriptProcess::ConsumeEscapeByte). Every line this process
    // printed since its previous screen started is removed, wherever it sits -- in Parallel
    // mode other processes' lines can be interleaved with it and are left untouched -- so a
    // status block redrawn with ESC[H updates in place like in a real terminal, instead of
    // piling up a new copy on every redraw. Output from before a process's first screen is
    // kept. Lines are removed back to front, so the positions of the ones before stay valid.
    void ResetConsoleScreen(ScriptProcess *owner)
    {
        if (m_consoleOpenLineOwner == owner)
        {
            m_consoleOpenLineOwner = nullptr;
        }
        unsigned &screen = m_consoleScreen[owner];
        if (screen > 0)
        {
            long lineEnd = m_consoleText->GetLastPosition();
            for (size_t i = m_consoleLines.size(); i-- > 0;)
            {
                const ConsoleLine line = m_consoleLines[i];
                const long lineStart = lineEnd - line.length;
                if (lineStart < 0)
                {
                    break; // bookkeeping out of step with the control -- never cut blindly
                }
                if (line.owner == owner)
                {
                    if (line.screen != screen)
                    {
                        break; // reached this process's output from before the current screen
                    }
                    m_consoleText->Remove(lineStart, lineEnd);
                    if (m_consoleOpenLineOwner != nullptr && lineStart < m_consoleOpenLineStart)
                    {
                        m_consoleOpenLineStart -= line.length;
                        m_consoleOpenLineEnd -= line.length;
                    }
                    m_consoleLines.erase(m_consoleLines.begin() + static_cast<std::ptrdiff_t>(i));
                }
                lineEnd = lineStart;
            }
        }
        ++screen;
    }

    // Drops the oldest lines once the console holds kConsoleMaxLines + kConsoleTrimSlack of
    // them (in one batch, not one line per append), keeping the still-open line's positions
    // valid by shifting them along with the removed text.
    void TrimConsoleHistory()
    {
        if (m_consoleLines.size() <= kConsoleMaxLines + kConsoleTrimSlack)
        {
            return;
        }
        long removed = 0;
        while (m_consoleLines.size() > kConsoleMaxLines)
        {
            removed += m_consoleLines.front().length;
            m_consoleLines.pop_front();
        }
        removed = std::min(removed, m_consoleText->GetLastPosition());
        m_consoleText->Remove(0, removed);
        if (m_consoleOpenLineOwner != nullptr)
        {
            m_consoleOpenLineStart -= removed;
            m_consoleOpenLineEnd -= removed;
        }
    }

    // Sizes m_consoleContent inside the m_consolePanel viewport -- see m_consoleContent.
    // Height is always the console's *open* height, whatever the viewport currently is, so
    // the open/close animation never resizes m_consoleText; width follows the viewport except
    // while the settings drawer animates (m_consoleFrozenWidth). SetSize is skipped when
    // nothing changed, which is the common case on every animation tick.
    void LayoutConsoleContent()
    {
        if (m_consoleContent == nullptr)
        {
            return;
        }
        const int width = m_consoleFrozenWidth > 0 ? m_consoleFrozenWidth : m_consolePanel->GetClientSize().GetWidth();
        const wxRect wanted(0, 0, std::max(width, 0), m_consoleOpenHeight);
        if (m_consoleContent->GetRect() != wanted)
        {
            m_consoleContent->SetSize(wanted);
        }
    }

    // Called from ScriptProcess::DrainStream when a '\n' arrives immediately after a '\r' that
    // was already displayed as a provisional update (a normal Windows "\r\n" line ending, not a
    // fresh blank line) -- there's nothing new to show, but the open line still needs to stop
    // being replaceable so the next update starts a new line instead of overwriting this one.
    void CloseConsoleLine(ScriptProcess *owner, bool isError)
    {
        if (m_consoleOpenLineOwner == owner && m_consoleOpenLineIsError == isError)
        {
            m_consoleOpenLineOwner = nullptr;
        }
    }

    // Called from ModelListProcess::OnTerminate (public for the same reason as above) once
    // list_google_models.exe/list_openai_models.exe exits. Parses stdout's plain-text bullet
    // list ("- model-id" lines, one per model -- see print_models() in both scripts) into that
    // translator's Model dropdown; a non-zero exit or an empty result just logs to the console
    // and leaves whatever the dropdown already had alone.
    void OnModelListFetched(const wxString &translator, int exitStatus, const wxString &requestedApiKey,
                             const wxString &stdoutText, const wxString &stderrText)
    {
        const wxString *lastRequested = LastFetchedKeyFor(translator);
        if (lastRequested != nullptr && *lastRequested != requestedApiKey)
        {
            // The key changed again while this fetch was in flight -- a fresher request has
            // already been fired (or will be, from the field's next kill-focus), so this
            // result no longer reflects what's actually in the field. Drop it rather than
            // risk clobbering a newer/in-progress fetch's result with a stale one.
            return;
        }

        const wxString label = "Models:" + translator;
        wxArrayString models;
        if (exitStatus == 0)
        {
            wxStringTokenizer tokenizer(stdoutText, "\n");
            while (tokenizer.HasMoreTokens())
            {
                wxString line = tokenizer.GetNextToken();
                line.Trim(true).Trim(false);
                if (line.StartsWith("- "))
                {
                    models.Add(line.Mid(2).Trim(true).Trim(false));
                }
            }
        }

        if (models.IsEmpty())
        {
            wxString trimmedStderr = stderrText;
            trimmedStderr.Trim(true).Trim(false);
            wxString detail = trimmedStderr;
            if (detail.IsEmpty())
            {
                detail = stdoutText;
                detail.Trim(true).Trim(false);
            }
            AppendConsoleLine(label, detail.IsEmpty() ? "Could not refresh model list." : "Could not refresh model list: " + detail, true);
            return;
        }

        wxArrayString *cache = ModelOptionsForIfSupported(translator);
        if (cache != nullptr)
        {
            *cache = models;
        }
        AppendConsoleLine(label, wxString::Format("Loaded %zu model(s).", models.size()), false);
        ApplyModelOptionsToMatchingSlot(translator);
    }

    // Called from ModelListProcess::OnTerminate (public for the same reason as above), right
    // before it deletes itself, to stop polling it -- and stop the poll timer entirely once
    // nothing's left to drain.
    void UnregisterModelListFetch(ModelListProcess *process)
    {
        m_activeModelListFetches.erase(
            std::remove(m_activeModelListFetches.begin(), m_activeModelListFetches.end(), process),
            m_activeModelListFetches.end());
        if (m_activeModelListFetches.empty())
        {
            m_modelFetchPollTimer.Stop();
        }
    }

    // Called from ScriptProcess::DrainStream (public for the same reason as above) whenever a
    // line matching the "PROGRESS: <0-100>" convention is recognized, instead of printing it
    // to the console. fraction is already clamped to [0, 1].
    void OnScriptProgressLine(size_t fileIndex, double fraction)
    {
        if (fileIndex < m_files.size())
        {
            m_files[fileIndex].progress = fraction;
            UpdateRunProgress();
            UpdateFileStatusCell(fileIndex);
        }
    }

    // Repaints just one row's Status cell from its current FileEntry state, instead of
    // RefreshList()'s full DeleteAllItems()+rebuild -- a per-block PROGRESS line can arrive
    // many times per file, and Parallel mode has up to a batch's worth of files reporting at
    // once, so rebuilding the entire list on every single one would be wasteful and would
    // fight the user's own selection/scroll position. Status *transitions* (queued -> running
    // -> done) are infrequent enough that they still just go through RefreshList() as before.
    void UpdateFileStatusCell(size_t fileIndex)
    {
        if (fileIndex >= m_files.size())
        {
            return;
        }
        m_filesList->SetTextValue(EncodeStatusCellValue(m_files[fileIndex]), static_cast<unsigned int>(fileIndex), 1);
    }

    bool IsReorderingFiles() const
    {
        return !m_dragRows.empty();
    }

    void HideReorderIndicator()
    {
        if (m_dropIndicatorFrame != nullptr)
        {
            m_dropIndicatorFrame->Hide();
        }
    }

    void UpdateReorderIndicator(const wxPoint &clientPos)
    {
        wxDataViewItem item;
        wxDataViewColumn *col = nullptr;
        m_filesList->HitTest(clientPos, item, col);

        if (item.IsOk())
        {
            const wxRect rect = m_filesList->GetItemRect(item);
            m_dropTargetRow = m_filesList->ItemToRow(item);
            m_dropBefore = clientPos.y < rect.GetTop() + rect.GetHeight() / 2;
        }
        else if (!m_files.empty())
        {
            m_dropTargetRow = static_cast<int>(m_files.size()) - 1;
            m_dropBefore = false;
        }
        else
        {
            m_dropTargetRow = -1;
        }

        ShowInsertionLine();
        MoveDragGhost(m_filesList->ClientToScreen(clientPos));
    }

    void CompleteReorderDrag(const wxPoint &clientPos)
    {
        UpdateReorderIndicator(clientPos);

        if (!m_dragRows.empty() && m_dropTargetRow >= 0)
        {
            int insertIndex = m_dropBefore ? m_dropTargetRow : m_dropTargetRow + 1;

            std::vector<FileEntry> moving;
            moving.reserve(m_dragRows.size());
            for (const size_t row : m_dragRows)
            {
                moving.push_back(m_files[row]);
            }

            for (auto it = m_dragRows.rbegin(); it != m_dragRows.rend(); ++it)
            {
                if (static_cast<int>(*it) < insertIndex)
                {
                    --insertIndex;
                }
                m_files.erase(m_files.begin() + static_cast<std::ptrdiff_t>(*it));
            }

            insertIndex = std::clamp(insertIndex, 0, static_cast<int>(m_files.size()));
            m_files.insert(m_files.begin() + insertIndex, moving.begin(), moving.end());

            RefreshList();
            m_filesList->UnselectAll();
            for (size_t i = 0; i < moving.size(); ++i)
            {
                m_filesList->SelectRow(static_cast<unsigned int>(insertIndex + i));
            }
        }

        EndReorderDrag();
    }

private:
    AccentComboBox *m_modeCombo = nullptr;
    AccentCheckBox *m_alternateRowsCheck = nullptr;
    AccentCheckBox *m_roundCornersCheck = nullptr;
    AccentTextCtrl *m_batchSizeField = nullptr;

    // SRTranslate settings.ini mirror -- see BuildUi()/SaveSettings()/LoadSettings(). This app's
    // own settings.ini (next to the exe, see ResolveIniPath()) doubles as the SRTranslate
    // script's config file too: the script is launched with this exe's directory as its cwd, so
    // its relative "settings.ini" open() resolves to the very same file.
    AccentTextCtrl *m_blockSizeField = nullptr;
    AccentComboBox *m_sourceLangCombo = nullptr;
    AccentComboBox *m_targetLangCombo = nullptr;
    AccentTextCtrl *m_retryDelayField = nullptr;
    AccentTextCtrl *m_maxRetriesField = nullptr;

    // Output folder: unchecked (default) means "next to the input file", matching
    // translate_file()'s own default in SRTranslate.py -- the checkbox's state is what decides
    // whether SETTINGS/output_folder is written at all (see SaveSettings()), the same
    // present-means-on convention agent2/agent3 use above.
    AccentCheckBox *m_outputFolderCheck = nullptr;
    AccentTextCtrl *m_outputFolderField = nullptr;
    AccentButton *m_outputFolderBrowseBtn = nullptr;
    // Remembers the field's real path across an unchecked period, independently of
    // SETTINGS/output_folder (only ever written while checked -- see SaveSettings()), so
    // toggling the checkbox off and back on restores it instead of losing it. Kept in sync by
    // OnOutputFolderEnabledChanged() and persisted via its own always-written ini key
    // (SETTINGS/output_folder_path) -- see both for the full picture.
    wxString m_outputFolderSavedPath;

    // Editable role part of the translation prompt ([PROMPT]/prompt) + its Reset-to-default
    // button -- see kDefaultPrompt.
    AccentTextCtrl *m_promptField = nullptr;
    AccentButton *m_promptResetBtn = nullptr;

    AccentTextCtrl *m_logFileField = nullptr;
    AccentTextCtrl *m_logSizeField = nullptr;

    // Sidebar footer -- see BuildUi()'s stretch spacer for how this stays pinned to the
    // panel's bottom edge without overlapping the settings above it.
    wxHyperlinkCtrl *m_authorLink = nullptr;

    // Each of the three agent slots' translator choice plus that translator's model/API key --
    // Model and API only ever show the currently-selected translator's own values, remembered
    // per-translator (not per-slot) in the m_*Model/m_*Api members below, matching how
    // SRTranslate.py itself keys [MODELS]/[KEYS] by translator name rather than by agent slot --
    // so picking the same translator in two slots shows the same Model/API there too, and
    // switching a slot's translator back and forth doesn't lose edits.
    AccentComboBox *m_agent1Combo = nullptr;
    AccentComboBox *m_model1Combo = nullptr;
    wxHyperlinkCtrl *m_apiLink1 = nullptr;
    AccentTextCtrl *m_apiField1 = nullptr;
    AccentButton *m_apiBrowseBtn1 = nullptr;
    // Only shown for CUSTOM (see TranslatorNeedsUrl()) -- the endpoint base URL a
    // user-supplied OpenAI-compatible aggregator (aitunnel.ru, airouter.io, ...) requests
    // are sent to. Field order within a slot is Agent, URL, API, Model, per UrlStateFor().
    // Editable combo (see CustomUrlPresetOptions()/BuildUi()): a couple of known aggregators
    // are pickable, but any other OpenAI-compatible endpoint can still be typed by hand.
    AccentComboBox *m_urlField1 = nullptr;
    wxString m_currentAgentTranslator1 = "GOOGLE";
    AccentComboBox *m_agent2Combo = nullptr;
    AccentComboBox *m_model2Combo = nullptr;
    wxHyperlinkCtrl *m_apiLink2 = nullptr;
    AccentTextCtrl *m_apiField2 = nullptr;
    AccentButton *m_apiBrowseBtn2 = nullptr;
    AccentComboBox *m_urlField2 = nullptr;
    wxString m_currentAgentTranslator2 = "GPT";
    AccentComboBox *m_agent3Combo = nullptr;
    AccentComboBox *m_model3Combo = nullptr;
    wxHyperlinkCtrl *m_apiLink3 = nullptr;
    AccentTextCtrl *m_apiField3 = nullptr;
    AccentButton *m_apiBrowseBtn3 = nullptr;
    AccentComboBox *m_urlField3 = nullptr;
    wxString m_currentAgentTranslator3 = "DEEPL";

    // Every slot's API/Model rows can be hidden depending on the translator currently shown
    // there (GOOGLE needs neither; DEEPL needs no Model -- see TranslatorNeedsApiKey()/
    // TranslatorNeedsModel(), UpdateAgentSlotVisibility()), not just on the 2nd/3rd slots'
    // opt-in checkbox, so all three slots need their own *Block/*SlotContainer members now.
    // The *Block sizers are the nested (gap + row) wrapper for each API/Model row -- see
    // BuildUi() -- kept as members purely so UpdateAgentSlotVisibility() can Show()/Hide()
    // them; the *SlotContainer sizers are each slot's own top-level vertical sizer, needed as
    // the parent to call Show()/Hide() on those children (wxSizer::Show() only searches its
    // own direct items).
    AccentCheckBox *m_agent2EnableCheck = nullptr;
    AccentCheckBox *m_agent3EnableCheck = nullptr;
    wxSizer *m_agent1SlotContainer = nullptr;
    wxSizer *m_agent1UrlBlock = nullptr;
    wxSizer *m_agent1ApiBlock = nullptr;
    wxSizer *m_agent1ModelBlock = nullptr;
    wxSizer *m_agent2SlotContainer = nullptr;
    wxSizer *m_agent2UrlBlock = nullptr;
    wxSizer *m_agent2ApiBlock = nullptr;
    wxSizer *m_agent2ModelBlock = nullptr;
    wxSizer *m_agent3SlotContainer = nullptr;
    wxSizer *m_agent3UrlBlock = nullptr;
    wxSizer *m_agent3ApiBlock = nullptr;
    wxSizer *m_agent3ModelBlock = nullptr;
    wxString m_geminiModel = "gemini-flash-lite-latest";
    wxString m_gptModel = "gpt-4o-mini";
    // CLAUDE: Anthropic Messages API -- see ClaudeTranslate.py.
    wxString m_claudeModel = "claude-opus-5-5";
    wxString m_deeplModel = "deepl";
    // GOOGLE (free Google Translate) needs neither a key nor a model -- see
    // TranslatorNeedsApiKey()/TranslatorNeedsModel() -- so these two are never shown or
    // persisted to the ini; they exist purely so ModelStateFor()/ApiStateFor() have somewhere
    // to route GOOGLE without aliasing onto GEMINI's real state.
    wxString m_googleModel = "google";
    wxString m_googleApi;
    wxString m_geminiApi;
    wxString m_gptApi;
    wxString m_claudeApi;
    wxString m_deeplApi;
    // CUSTOM: a user-supplied OpenAI-compatible aggregator (aitunnel.ru by default, or any
    // other endpoint such as airouter.io) -- see CustomTranslate.py. Unlike the other three
    // translators its model has no fixed catalog to fall back on, so the default is left
    // blank rather than guessing a model name that may not exist on the user's own endpoint.
    wxString m_customModel;
    wxString m_customApi;
    wxString m_customUrl = "https://api.aitunnel.ru/v1";

    // Model lists fetched from list_google_models.exe/list_openai_models.exe/
    // list_custom_models.exe -- see MaybeRefreshModelsFor()/OnModelListFetched(). Empty until
    // the first successful fetch for that translator (or if none has ever succeeded), in which
    // case the Model combo just shows the one persisted model string as before. The
    // *ApiKeyFetched strings are the API key value each list was last fetched (or requested)
    // for, so a re-fetch only fires when the key actually changes -- and a result belonging to
    // a since-superseded key can be told apart from a current one. DeepL has no listing
    // script, so it gets neither. m_customUrlFetched is CUSTOM's own extra trigger: its model
    // list depends on the endpoint URL too, not just the key (see MaybeRefreshModelsFor()).
    wxArrayString m_geminiModelOptions;
    wxArrayString m_gptModelOptions;
    wxArrayString m_claudeModelOptions;
    wxArrayString m_customModelOptions;
    wxString m_geminiApiKeyFetched;
    wxString m_gptApiKeyFetched;
    wxString m_claudeApiKeyFetched;
    wxString m_customApiKeyFetched;
    wxString m_customUrlFetched;

    wxPanel *m_settingsPanel = nullptr;
    wxBoxSizer *m_layoutSizer = nullptr;
    wxDataViewListCtrl *m_filesList = nullptr;
    EmptyListHint *m_emptyListHint = nullptr;
    wxDataViewColumn *m_fileColumn = nullptr;
    wxDataViewColumn *m_statusColumn = nullptr;
    // Owned by m_statusColumn (which owns its renderer, like any wxDataViewColumn) -- kept as
    // its own member too purely so ApplyTheme() can push accent/track colors into it.
    StatusCellRenderer *m_statusCellRenderer = nullptr;
    static constexpr int kSideColumnWidth = 100;
    static constexpr int kFileColumnMinWidth = 100;

    // Fixed size for a "compact" control -- short numeric fields (e.g. Batch size) and any
    // combobox that only ever needs to show a couple digits or a short code, as opposed to
    // AccentComboBox's default best-size (120px wide) meant for longer choice text. Not a
    // general min-size floor: only apply this where the field's content is genuinely short, or
    // the label/value will get clipped.
    //
    // kCompactControlWidth is for a bare AccentTextCtrl (no dropdown arrow to make room for).
    // kCompactComboWidth is for an AccentComboBox at the same height: it reserves the fixed
    // 24px arrow zone (AccentComboBox::kArrowZoneWidth) plus padding that kCompactControlWidth
    // has no room for, so a combo needs the wider of the two even for equally short content
    // (e.g. language codes "RU"/"Auto") -- using kCompactControlWidth for a combo clips its text.
    static constexpr int kCompactControlWidth = 34;
    static constexpr int kCompactComboWidth = 64;
    static constexpr int kCompactControlHeight = 22;

    // Vertical gaps between settings-drawer rows: a tight gap between rows that belong to the
    // same logical block (so they read as belonging together -- e.g. an agent slot's own
    // Agent/API/Model rows), and a wider gap marking the start of a new block (e.g. one agent
    // slot to the next). Sized to match what these used to be scoped to just the agent slots
    // before being applied to every row in the drawer.
    static constexpr int kSettingsRowGap = 3;
    static constexpr int kSettingsBlockGap = 14;

    std::vector<size_t> m_dragRows;
    int m_dropTargetRow = -1;
    bool m_dropBefore = true;
    wxFrame *m_dragGhostFrame = nullptr;
    wxStaticBitmap *m_dragGhostIcon = nullptr;
    wxStaticText *m_dragGhostLabel = nullptr;
    wxFrame *m_dropIndicatorFrame = nullptr;

    std::deque<size_t> m_pendingFileIndices;
    wxString m_runCommandBase;
    int m_maxConcurrentRuns = 1;
    int m_activeRunCount = 0;
    bool m_batchRunning = false;
    AccentProgressBar *m_progressBar = nullptr;

    // In-app console panel: every launched script runs with its console window hidden and
    // its stdout/stderr redirected (see ScriptProcess::Redirect()); m_consolePollTimer drains
    // whatever's currently running into m_consoleText instead. This is what lets "Parallel"
    // mode (up to 10 concurrent processes) funnel into one merged log without ever spawning
    // real console windows to collect from.
    std::vector<ScriptProcess *> m_activeProcesses;
    wxPanel *m_consolePanel = nullptr;
    // m_consolePanel is only a clipping viewport: its height is what the open/close animation
    // (and the sash) change. Everything visible -- header row + m_consoleText -- lives in
    // m_consoleContent, which is always m_consoleOpenHeight tall and pinned to the viewport's
    // top-left, so animating the console only *moves* the text control and never resizes it.
    // That matters because a RichEdit scrolled to the bottom re-measures every line above
    // the visible area on each resize; with a long log full of emoji (SRTranslate's status
    // screen) that's ~250-400ms per 15ms animation tick -- the whole form stutters. See
    // LayoutConsoleContent().
    wxPanel *m_consoleContent = nullptr;
    // While the settings drawer animates, the console content's width is held at this value
    // (0 = follow the viewport) so the text control is re-laid-out once, not on every tick.
    int m_consoleFrozenWidth = 0;
    // Every logical line currently in m_consoleText, oldest first: its length in text-control
    // positions ('\n' included), which process wrote it (nullptr = the form itself) and which
    // of that process's "screens" it belongs to (see ResetConsoleScreen). Lets
    // TrimConsoleHistory()/ResetConsoleScreen() remove lines without asking the control to
    // search its own text.
    struct ConsoleLine
    {
        long length;
        ScriptProcess *owner;
        unsigned screen;
    };
    std::deque<ConsoleLine> m_consoleLines;
    // Per running process: number of its current screen (0 = it never asked for one).
    std::map<ScriptProcess *, unsigned> m_consoleScreen;
    // Console history cap: the cost of any re-layout of m_consoleText (window/drawer resize,
    // sash drag) and of each append grows with the amount of text in it.
    static constexpr size_t kConsoleMaxLines = 2000;
    static constexpr size_t kConsoleTrimSlack = 200;
    wxTextCtrl *m_consoleText = nullptr;

    // Tracks the one console line -- if any -- that's still "open" for in-place replacement,
    // i.e. the last thing AppendConsoleLine wrote didn't end in a real '\n' yet (a '\r'-only
    // status update, like ffmpeg's progress line). nullptr owner means nothing is open, e.g.
    // right after a genuine '\n' closes it out or the owning process has finished -- see
    // AppendConsoleLine/CloseConsoleLine and ScriptProcess::DrainStream.
    ScriptProcess *m_consoleOpenLineOwner = nullptr;
    bool m_consoleOpenLineIsError = false;
    long m_consoleOpenLineStart = wxNOT_FOUND;
    long m_consoleOpenLineEnd = wxNOT_FOUND;
    bool m_consoleOpen = false;
    int m_consoleHeight = 0;
    // The height the console panel animates open to -- distinct from m_consoleHeight (its
    // *current* height, which passes through every value in between while animating and
    // sits at 0 while closed). Dragging m_consoleSash while open updates both together;
    // toggling closed and back open always returns to this remembered height. Persisted
    // to the ini so a manually-resized panel doesn't need re-dragging on every launch.
    int m_consoleOpenHeight = 200;
    wxTimer m_consoleAnimTimer;
    wxTimer m_consolePollTimer;
    ResizeSash *m_consoleSash = nullptr;

    // In-flight list_google_models.exe/list_openai_models.exe launches -- see
    // StartModelListFetch()/UnregisterModelListFetch(). m_modelFetchPollTimer drains each one's
    // pipes regularly (ModelListProcess::PollOutput) so a long model listing can't fill the OS
    // pipe buffer and block the child on its own stdout write forever; distinct from
    // m_consolePollTimer since that one only runs while a batch file-run is in progress, which
    // a model refresh has nothing to do with.
    std::vector<ModelListProcess *> m_activeModelListFetches;
    wxTimer m_modelFetchPollTimer;
    static constexpr int kConsoleMinHeight = 80;
    static constexpr int kConsoleMaxHeight = 480;

    std::vector<FileEntry> m_files;
    std::vector<ScriptEntry> m_scripts;
    std::vector<AccentButton *> m_buttons;
    std::vector<AccentButton *> m_iconButtons;
    wxString m_iniPath;
    bool m_roundCorners = true;
    bool m_settingsOpen = false;
    int m_settingsWidth = 0;
    // Same relationship to m_settingsWidth as m_consoleOpenHeight has to m_consoleHeight
    // above -- the remembered/persisted open width, not the current mid-animation width.
    int m_settingsOpenWidth = 280;
    wxTimer m_settingsTimer;
    ResizeSash *m_settingsSash = nullptr;
    static constexpr int kSettingsMinWidth = 160;
    static constexpr int kSettingsMaxWidth = 640;

#ifdef _WIN32
    // ApplyTheme() otherwise only runs at startup, so switching Windows between light
    // and dark (or changing the accent color) left the app stuck on its launch-time
    // look until restarted, unlike every other app that follows the system setting live.
    // Windows broadcasts WM_SETTINGCHANGE with "ImmersiveColorSet" for the light/dark
    // toggle and WM_DWMCOLORIZATIONCOLORCHANGED for the accent color.
    WXLRESULT MSWWindowProc(WXUINT message, WXWPARAM wParam, WXLPARAM lParam) override
    {
        if ((message == WM_SETTINGCHANGE && lParam != 0 &&
             lstrcmpiW(reinterpret_cast<LPCWSTR>(lParam), L"ImmersiveColorSet") == 0) ||
            message == WM_DWMCOLORIZATIONCOLORCHANGED)
        {
            ApplyTheme();
        }
        return wxFrame::MSWWindowProc(message, wParam, lParam);
    }
#endif

    bool IsDarkTheme() const
    {
#ifdef _WIN32
        // wxSYS_COLOUR_WINDOW never reflects Windows dark mode (it's an app-level
        // preference, not a system color); read the real setting from the registry.
        DWORD value = 1;
        DWORD size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                         L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS)
        {
            return value == 0;
        }
#endif

        const wxColour window = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);
        return (window.Red() + window.Green() + window.Blue()) / 3 < 128;
    }

    wxColour GetAccentColor() const
    {
#ifdef _WIN32
        // DwmGetColorizationColor can report a stale/black value right after launch when
        // Windows accent is set to "Automatic", so read the persisted value directly instead.
        DWORD value = 0;
        DWORD size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor",
                         RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS)
        {
            const BYTE r = static_cast<BYTE>(value & 0xFF);
            const BYTE g = static_cast<BYTE>((value >> 8) & 0xFF);
            const BYTE b = static_cast<BYTE>((value >> 16) & 0xFF);
            return wxColour(r, g, b);
        }
#endif
        return wxColour(45, 110, 220);
    }

    wxColour GetHoverColor() const
    {
        const wxColour base = GetAccentColor();
        return wxColour(static_cast<unsigned char>(base.Red() + (255 - base.Red()) * 0.18),
                        static_cast<unsigned char>(base.Green() + (255 - base.Green()) * 0.18),
                        static_cast<unsigned char>(base.Blue() + (255 - base.Blue()) * 0.18));
    }

    void ApplyTextColor(wxWindow *window, const wxColour &color)
    {
        if (window == nullptr)
        {
            return;
        }

        window->SetForegroundColour(color);
        for (wxWindow *child : window->GetChildren())
        {
            ApplyTextColor(child, color);
        }
    }

    // AccentButton, AccentComboBox, and AccentTextCtrl all paint their own anti-aliased
    // rounded corners/borders and don't need a native window-region clip -- every themed
    // control in this project is now one of those, so there's no more use for the old
    // SetWindowRgn-based ApplyControlCorners()/ApplyControlBorder() machinery.

    void ApplyTheme()
    {
        const bool dark = IsDarkTheme();
#ifdef _WIN32
        // MSWEnableDarkMode() in CFormsApp::OnInit() sets up wx's own MSW dark-mode support
        // once, before any window exists -- that's what the DataView column header's built-in
        // dark custom-draw (wxMSWHeaderCtrl, checking wxMSWDarkMode::IsActive() internally, per
        // wx's own comments) and the native scrollbars pick up at creation time, matching
        // whatever the OS reported at launch. Getting this to live-update after that has been
        // tried multiple ways and none held up under real testing (toggling BOTH
        // AppsUseLightTheme and SystemUsesLightTheme together, the way Windows' own combined
        // light/dark switch actually does it, not just one key in isolation):
        //   - wxApp::SetAppearance() -- the documented live-update entry point -- always
        //     returns AppearanceResult::CannotChange once a top-level window exists (confirmed
        //     by logging its return value).
        //   - Re-calling MSWEnableDarkMode() + broadcasting WM_SYSCOLORCHANGE to the frame
        //     (mirroring what wx's own SetAppearance() does internally per src/msw/darkmode.cpp)
        //     appeared to work in one early test session, but did not reproduce reliably on a
        //     clean run with both registry keys toggled together -- header stayed on the
        //     pre-switch colors. Adding RefreshImmersiveColorPolicyState() (uxtheme.dll ordinal
        //     104, the cache-invalidation call win32-darkmode uses before re-checking dark mode
        //     state) beforehand didn't change the outcome either.
        //   - SetWindowTheme(hwnd, L"DarkMode_Explorer"/L"Explorer", ...) + WM_THEMECHANGED,
        //     applied recursively to the DataView's native child windows, actively broke the
        //     header's normally-correct *fresh-launch* rendering -- it isn't a native
        //     SysHeader32, so forcing a visual style onto it was never the right lever.
        //   - A plain forced repaint (InvalidateRect+UpdateWindow, no theme APIs) changed
        //     nothing, confirming the control's own state -- not just its paint timing -- is
        //     what's stuck.
        // Net result: the header background and the file-list/console scrollbars do not
        // reliably follow a live theme switch, and no application-level fix found so far holds
        // up under testing. The title bar below is a separate, unrelated mechanism (DWM, not
        // wx's own dark-mode support) and IS reliably fixable, which is why only it gets a live
        // re-apply here.
        constexpr DWORD kDwmwaUseImmersiveDarkMode = 20; // DWMWA_USE_IMMERSIVE_DARK_MODE
        const BOOL useDarkTitleBar = dark ? TRUE : FALSE;
        const HWND hwnd = static_cast<HWND>(GetHandle());
        DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &useDarkTitleBar, sizeof(useDarkTitleBar));
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
#endif
        const wxColour background = dark ? wxColour(35, 40, 48) : wxColour(247, 248, 250);
        const wxColour surface = dark ? wxColour(45, 51, 60) : wxColour(255, 255, 255);
        const wxColour text = dark ? wxColour(235, 238, 242) : wxColour(30, 35, 42);
        const wxColour accent = GetAccentColor();

        SetBackgroundColour(background);
        SetForegroundColour(text);
        ApplyTextColor(this, text);
        if (m_settingsPanel != nullptr)
        {
            m_settingsPanel->SetBackgroundColour(surface);
            m_settingsPanel->SetForegroundColour(text);
        }
        if (m_consolePanel != nullptr)
        {
            // Same light/dark split as the rest of the app, just a bit darker than "surface"
            // so it still reads as its own panel (was previously hard-coded to always look
            // like a black terminal, which fought the light theme).
            const wxColour consoleBg = dark ? wxColour(18, 18, 20) : wxColour(233, 234, 237);
            const wxColour consoleFg = dark ? wxColour(210, 210, 210) : wxColour(30, 35, 42);
            m_consolePanel->SetBackgroundColour(consoleBg);
            m_consoleContent->SetBackgroundColour(consoleBg);
            m_consoleText->SetBackgroundColour(consoleBg);
            m_consoleText->SetForegroundColour(consoleFg);
            ApplyTextColor(m_consolePanel, consoleFg);
            m_consoleText->Refresh();
        }

        // Filled buttons (accent background, white label - e.g. "Run Script") and
        // Fluent-style icon buttons (no fill, just an accent/hover-colored glyph) both
        // draw themselves; just push the current colors and let them repaint.
        const wxColour hover = GetHoverColor();
        for (auto *button : m_buttons)
        {
            button->SetAccentColor(accent);
            button->SetHoverColor(hover);
            button->SetRoundCorners(m_roundCorners);
        }
        for (auto *button : m_iconButtons)
        {
            button->SetAccentColor(accent);
            button->SetHoverColor(hover);
            button->SetRoundCorners(m_roundCorners);
        }

        for (auto *combo : {m_modeCombo, m_sourceLangCombo, m_targetLangCombo,
                            m_agent1Combo, m_model1Combo, m_agent2Combo, m_model2Combo,
                            m_agent3Combo, m_model3Combo,
                            m_urlField1, m_urlField2, m_urlField3})
        {
            if (combo != nullptr)
            {
                combo->SetBackgroundColour(surface);
                combo->SetForegroundColour(text);
                combo->SetAccentColor(accent);
                combo->SetRoundCorners(m_roundCorners);
                combo->Refresh();
            }
        }

        for (auto *field : {m_batchSizeField, m_blockSizeField, m_retryDelayField, m_maxRetriesField,
                            m_outputFolderField, m_promptField, m_logFileField, m_logSizeField,
                            m_apiField1, m_apiField2, m_apiField3})
        {
            if (field != nullptr)
            {
                field->SetBackgroundColour(surface);
                field->SetForegroundColour(text);
                field->SetAccentColor(accent);
                field->SetRoundCorners(m_roundCorners);
                field->Refresh();
            }
        }

        // ApplyTextColor(this, text) above already recolored these to the plain text color;
        // re-paint them in the accent color (and keep that color after being clicked) so they
        // still read as links rather than blending into the surrounding labels.
        for (auto *link : {m_apiLink1, m_apiLink2, m_apiLink3, m_authorLink})
        {
            if (link != nullptr)
            {
                link->SetBackgroundColour(surface);
                link->SetNormalColour(accent);
                link->SetVisitedColour(accent);
                link->SetHoverColour(hover);
                link->Refresh();
            }
        }

        m_filesList->SetBackgroundColour(surface);
        m_filesList->SetForegroundColour(text);
        if (m_emptyListHint != nullptr)
        {
            m_emptyListHint->SetBackgroundMatch(surface);
        }
        for (auto *checkBox : {m_roundCornersCheck, m_alternateRowsCheck, m_agent2EnableCheck, m_agent3EnableCheck,
                               m_outputFolderCheck})
        {
            if (checkBox != nullptr)
            {
                checkBox->SetBackgroundColour(surface);
                checkBox->SetForegroundColour(text);
                checkBox->SetAccentColor(accent);
            }
        }
        const wxColour sashTrack = dark ? wxColour(70, 76, 86) : wxColour(224, 226, 230);
        if (m_progressBar != nullptr)
        {
            m_progressBar->SetAccentColor(accent);
            m_progressBar->SetTrackColor(sashTrack);
        }
        if (m_statusCellRenderer != nullptr)
        {
            m_statusCellRenderer->SetAccentColor(accent);
            m_statusCellRenderer->SetTrackColor(sashTrack);
            m_filesList->Refresh();
        }
        if (m_emptyListHint != nullptr)
        {
            m_emptyListHint->SetAccentColor(accent);
        }
        if (m_settingsSash != nullptr)
        {
            m_settingsSash->SetAccentColor(accent);
            m_settingsSash->SetTrackColor(sashTrack);
        }
        if (m_consoleSash != nullptr)
        {
            m_consoleSash->SetAccentColor(accent);
            m_consoleSash->SetTrackColor(sashTrack);
        }
        Layout();
        Refresh();
    }

    void OnMainFrameShow(wxShowEvent &event)
    {
        event.Skip();
        if (event.IsShown())
        {
            CallAfter(&MainFrame::UpdateFileColumnWidth);
        }
    }

    void OnFilesListSize(wxSizeEvent &event)
    {
        event.Skip();
        UpdateFileColumnWidth();
    }

    // Toggles which of m_filesList/m_emptyListHint occupies their shared m_layoutSizer slot
    // to match whether there are any files -- see the class comment on EmptyListHint.
    void UpdateEmptyListHint()
    {
        if (m_emptyListHint == nullptr)
        {
            return;
        }
        const bool empty = m_files.empty();
        m_layoutSizer->Show(m_filesList, !empty);
        m_layoutSizer->Show(m_emptyListHint, empty);
        Layout();
    }

    void OnBrowseForFiles()
    {
        wxFileDialog dialog(this, "Add files", "", "", "All files (*.*)|*.*",
                            wxFD_OPEN | wxFD_MULTIPLE | wxFD_FILE_MUST_EXIST);
        if (dialog.ShowModal() == wxID_CANCEL)
        {
            return;
        }
        wxArrayString paths;
        dialog.GetPaths(paths);
        AddFiles(paths);
    }

    // Keeps Status at its own width and lets File absorb the rest, never below its minimum.
    void UpdateFileColumnWidth()
    {
        if (m_fileColumn == nullptr || m_statusColumn == nullptr)
        {
            return;
        }

        const int available = m_filesList->GetClientSize().GetWidth();
        m_fileColumn->SetWidth(std::max(kFileColumnMinWidth, available - m_statusColumn->GetWidth()));
    }

    void OnSettingsAnimation(wxTimerEvent &)
    {
        const int target = m_settingsOpen ? m_settingsOpenWidth : 0;
        const int step = m_settingsOpen ? 24 : -24;
        m_settingsWidth += step;
        bool finished = false;
        if ((m_settingsOpen && m_settingsWidth >= target) || (!m_settingsOpen && m_settingsWidth <= target))
        {
            m_settingsWidth = target;
            m_settingsTimer.Stop();
            finished = true;
        }
        // Freeze/Thaw batches this tick's resize+layout+repaint of every affected sibling
        // into one visible update instead of several partial ones -- complements
        // SetDoubleBuffered(true) above (see the constructor comment), doesn't depend on it.
        Freeze();
        m_settingsPanel->SetMinSize(wxSize(m_settingsWidth, -1));
        Layout();
        if (finished)
        {
            // The one console re-layout this animation costs (see m_consoleFrozenWidth).
            m_consoleFrozenWidth = 0;
            LayoutConsoleContent();
        }
        Thaw();
        // Thaw() (see wx's own src/msw/window.cpp: wxWindowMSW::DoThaw()) turns
        // WM_SETREDRAW back on and calls plain Refresh(), which only *invalidates*
        // (RedrawWindow with RDW_INVALIDATE, no RDW_UPDATENOW) -- it doesn't force the
        // pending WM_PAINT to actually run. WM_PAINT is the lowest-priority message in
        // the queue, so at this timer's 15ms tick rate the next WM_TIMER keeps winning
        // the race and the paint request from *this* tick never gets pumped before the
        // panel has already moved again -- every intermediate frame gets silently
        // coalesced away.
        //
        // wx's own Update() isn't enough either: it's a thin wrapper over
        // ::UpdateWindow(), and per Win32's own docs UpdateWindow "does not update child
        // windows" -- it forces *this* window's own pending paint synchronously but
        // leaves every child (m_consoleSash/m_settingsSash's resize-grip, the console's
        // "Console"+close-icon header row, etc.) still queued behind the next WM_TIMER,
        // so those specific child controls kept trailing a stale frame during the
        // animation even after adding the per-tick Update() above -- most visible
        // shrinking the console, where the sash/header need to erase the row they were
        // just drawn on rather than draw into blank space. The actual fix needs to
        // recurse into every descendant and force it to paint *now*, which needs the
        // raw Win32 call directly: RDW_ALLCHILDREN makes the invalidate cover every
        // child window's own paint region too, and RDW_UPDATENOW (in the same call)
        // paints all of that -- child windows first, up to this frame -- before
        // RedrawWindow returns, instead of just this one HWND.
        ::RedrawWindow(static_cast<HWND>(GetHandle()), nullptr, nullptr,
                       RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE | RDW_UPDATENOW);
    }

    void OnConsoleToggle(wxCommandEvent &)
    {
        m_consoleOpen = !m_consoleOpen;
        m_consoleSash->SetActive(m_consoleOpen);
        m_consoleAnimTimer.Start(15);
    }

    void OnConsoleAnimation(wxTimerEvent &)
    {
        const int target = m_consoleOpen ? m_consoleOpenHeight : 0;
        const int step = m_consoleOpen ? 20 : -20;
        m_consoleHeight += step;
        if ((m_consoleOpen && m_consoleHeight >= target) || (!m_consoleOpen && m_consoleHeight <= target))
        {
            m_consoleHeight = target;
            m_consoleAnimTimer.Stop();
        }
        Freeze();
        m_consolePanel->SetMinSize(wxSize(-1, m_consoleHeight));
        Layout();
        Thaw();
        // See the matching comment in OnSettingsAnimation.
        ::RedrawWindow(static_cast<HWND>(GetHandle()), nullptr, nullptr,
                       RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE | RDW_UPDATENOW);
    }

    void OnConsoleClear(wxCommandEvent &)
    {
        m_consoleText->Clear();
        m_consoleLines.clear();
        m_consoleScreen.clear();
    }

    // Polls every currently running script's redirected output and drains it into the
    // console panel; started when the first process launches, stopped once none are left.
    void OnConsolePollTimer(wxTimerEvent &)
    {
        // One call per process per tick: PumpOutput() already drains everything currently
        // available internally, and calling it exactly once per tick is what makes its
        // stalled-input nudge counter (a few consecutive idle *ticks*) mean what it says.
        for (ScriptProcess *process : m_activeProcesses)
        {
            process->PumpOutput();
        }
    }

    void OnModelFetchPollTimer(wxTimerEvent &)
    {
        for (ModelListProcess *process : m_activeModelListFetches)
        {
            process->PollOutput();
        }
    }

    // Everything the app needs at runtime besides the exe itself and settings.ini --
    // bin\, modules\, py_scripts\, ps_scripts\, cmd_scripts\ -- lives under this one
    // folder instead of loose next to the exe, so the portable Release\ folder is just
    // <exe>, settings.ini, and this. Doesn't itself check the folder exists; callers that
    // care (FindScriptsRoot, ConfigurePortableToolsEnvironment, etc.) already do.
    wxString GetPortableResourcesRoot() const
    {
        wxFileName executable(wxStandardPaths::Get().GetExecutablePath());
        return executable.GetPathWithSep() + "resources";
    }

    wxString FindScriptsRoot(const wxString &folderName) const
    {
        const wxString portablePath = GetPortableResourcesRoot() + wxFILE_SEP_PATH + folderName;
        if (wxDirExists(portablePath))
        {
            return portablePath;
        }

        // Dev/non-portable mode: nothing's been copied next to the exe, so fall back to this
        // project's own scripts in the source tree, under src/.<name>/ -- <name> is just the
        // running exe's own base name (e.g. "template" for template.exe), the same name CMake derives
        // the exe/target from in the first place (see CMakeLists.txt), so no separate
        // compile-time project-name macro is needed here. This is what lets several
        // independent projects' scripts live side by side under one src/ (src/.template/,
        // src/.MyTool/, ...) instead of each needing its own full repo copy.
        wxFileName executable(wxStandardPaths::Get().GetExecutablePath());
        const wxString projectName = executable.GetName();
        const wxString sourcePath = wxString::FromUTF8(C_FORMS_SOURCE_DIR) + wxFILE_SEP_PATH + "src" +
                                     wxFILE_SEP_PATH + "." + projectName + wxFILE_SEP_PATH + folderName;
        return wxDirExists(sourcePath) ? sourcePath : wxString();
    }

    wxString FindDependencies(const wxString &scriptPath, const wxString &rootPath, const wxString &fileName) const
    {
        wxFileName directory(scriptPath);
        wxString currentPath = directory.GetPath();
        const wxString normalizedRoot = wxFileName(rootPath, "").GetFullPath();

        while (!currentPath.empty() && currentPath.StartsWith(normalizedRoot))
        {
            const wxString dependencies = wxFileName(currentPath, fileName).GetFullPath();
            if (wxFileExists(dependencies))
            {
                return dependencies;
            }

            wxFileName parent(currentPath, "");
            const wxString parentPath = parent.GetPath();
            if (parentPath == currentPath)
            {
                break;
            }
            currentPath = parentPath;
        }
        return wxString();
    }

    // Used for PowerShell/Command scripts only now -- see DiscoverPythonScripts for Python,
    // which is discovered from built exes rather than a source tree like these two are.
    void DiscoverScriptsIn(const wxString &rootPath, const wxString &extension, const wxString &prefix)
    {
        if (rootPath.empty())
        {
            return;
        }

        wxArrayString files;
        wxDir::GetAllFiles(rootPath, &files, "*" + extension, wxDIR_FILES | wxDIR_DIRS);
        for (const auto &path : files)
        {
            wxFileName file(path);
            const wxString baseName = file.GetName();

            wxString relativePath = path.Mid(rootPath.length());
            while (relativePath.StartsWith("\\") || relativePath.StartsWith("/"))
            {
                relativePath.Remove(0, 1);
            }
            relativePath.Replace("\\", "/");
            const wxString id = prefix + "/" + relativePath.BeforeLast('.');
            // Show just the script's own name in the picker, not its type/path - the full id
            // (used for exe path resolution and INI persistence) still carries that detail.
            const wxString displayName = baseName;

            wxString dependencies;
            if (extension == ".ps1")
            {
                dependencies = FindDependencies(path, rootPath, "requirements.psd1");
            }
            m_scripts.push_back({id, displayName, path, dependencies});
        }
    }

    // Python scripts are discovered from their *built* exes rather than source .py files --
    // see DiscoverPythonScripts, and the "Python" bullet under "Script discovery vs.
    // execution" in CLAUDE.md for why py_scripts/ no longer contains source at all.
    void DiscoverScripts()
    {
        m_scripts.clear();
        DiscoverPythonScripts(FindScriptsRoot("py_scripts"));
        DiscoverScriptsIn(FindScriptsRoot("ps_scripts"), ".ps1", "PowerShell");
        DiscoverScriptsIn(FindScriptsRoot("cmd_scripts"), ".cmd", "Command");
        DiscoverScriptsIn(FindScriptsRoot("cmd_scripts"), ".bat", "Command");

        std::sort(m_scripts.begin(), m_scripts.end(), [](const ScriptEntry &left, const ScriptEntry &right)
                  { return left.displayName.CmpNoCase(right.displayName) < 0; });
    }

    // py_scripts/ in the portable build is built entirely by build-python-apps.ps1: every
    // discovered .py script becomes one flat <basename>.exe there, all sharing one
    // _internal\ (PyInstaller's "multipackage bundle" pattern -- see that script). So unlike
    // PowerShell/Command scripts, there's no source tree to scan here at all -- the exes
    // *are* the list of available Python scripts, one per top-level .exe.
    void DiscoverPythonScripts(const wxString &rootPath)
    {
        if (rootPath.empty())
        {
            return;
        }

        wxArrayString files;
        wxDir::GetAllFiles(rootPath, &files, "*.exe", wxDIR_FILES);
        for (const auto &path : files)
        {
            // _internal\ holds the shared Python runtime/dependencies, not scripts of its
            // own; some package can vendor a helper .exe in there too, so exclude by path
            // rather than trusting the file list to only ever contain real entry points.
            if (path.Find(wxFILE_SEP_PATH + "_internal" + wxFILE_SEP_PATH) != wxNOT_FOUND)
            {
                continue;
            }

            const wxString baseName = wxFileName(path).GetName();
            m_scripts.push_back({"Python/" + baseName, baseName, path, wxString()});
        }
    }

    const ScriptEntry *FindScriptById(const wxString &id) const
    {
        for (const auto &script : m_scripts)
        {
            if (script.id == id)
            {
                return &script;
            }
        }
        return nullptr;
    }

    // The form only ever runs this one script -- see OnRunScript. Looked up by id rather than
    // hardcoding its path/dependencies directly, so it still goes through the normal portable
    // vs. dev-mode resolution in DiscoverPythonScripts()/FindScriptsRoot().
    static constexpr const char *kActiveScriptId = "Python/SRTranslate";

    const ScriptEntry *FindActiveScript() const
    {
        return FindScriptById(kActiveScriptId);
    }

    wxString QuoteArgument(const wxString &argument) const
    {
        wxString quotedArgument = argument;
        quotedArgument.Replace("\"", "\\\"");
        return "\"" + quotedArgument + "\"";
    }

    bool ReadPowerShellToolCommands(const wxString &manifestPath, wxArrayString &commands, wxString &error) const
    {
        wxTextFile manifest;
        if (!manifest.Open(manifestPath))
        {
            error = "Unable to open " + manifestPath;
            return false;
        }

        for (size_t index = 0; index < manifest.GetLineCount(); ++index)
        {
            wxString line = manifest.GetLine(index);
            line.Trim(true).Trim(false);
            if (line.empty() || line.StartsWith("#"))
            {
                continue;
            }

            wxString property = line.BeforeFirst('=');
            property.Trim(true).Trim(false);
            if (property != "Command")
            {
                continue;
            }

            wxString value = line.AfterFirst('=');
            value.Trim(true).Trim(false);
            if (value.length() < 3 || (value[0] != '\'' && value[0] != '"'))
            {
                error = "Invalid Command value in " + manifestPath;
                return false;
            }

            const wxChar quote = value[0];
            const int closingQuote = value.Mid(1).Find(quote);
            if (closingQuote == wxNOT_FOUND)
            {
                error = "Unterminated Command value in " + manifestPath;
                return false;
            }

            const wxString command = value.Mid(1, static_cast<size_t>(closingQuote));
            if (command.empty() || command.Find('\\') != wxNOT_FOUND || command.Find('/') != wxNOT_FOUND)
            {
                error = "Command must be a file name in " + manifestPath;
                return false;
            }
            commands.Add(command);
        }

        manifest.Close();
        return true;
    }

    wxString GetPortableBinRoot() const
    {
        return GetPortableResourcesRoot() + wxFILE_SEP_PATH + "bin";
    }

    void AddDirectoriesToProcessPath(const wxArrayString &directories) const
    {
        wxString portableToolsPath;
        for (const auto &directory : directories)
        {
            if (!portableToolsPath.empty())
            {
                portableToolsPath += ";";
            }
            portableToolsPath += directory;
        }
        if (portableToolsPath.empty())
        {
            return;
        }

        wxString currentPath;
        wxGetEnv("PATH", &currentPath);
        if (currentPath.Find(portableToolsPath) == wxNOT_FOUND)
        {
            wxSetEnv("PATH", portableToolsPath + (currentPath.empty() ? wxString() : ";" + currentPath));
        }
    }

    void ConfigurePortableToolsEnvironment() const
    {
        const wxString binRoot = GetPortableBinRoot();
        if (!wxDirExists(binRoot))
        {
            return;
        }

        wxArrayString executables;
        wxDir::GetAllFiles(binRoot, &executables, "*.exe", wxDIR_FILES | wxDIR_DIRS);
        wxArrayString toolDirectories;
        for (const auto &executable : executables)
        {
            const wxString directory = wxFileName(executable).GetPath();
            if (toolDirectories.Index(directory, false) == wxNOT_FOUND)
            {
                toolDirectories.Add(directory);
            }
        }
        AddDirectoriesToProcessPath(toolDirectories);
    }

    void ConfigurePortablePowerShellModuleEnvironment() const
    {
        const wxString modulesRoot = GetPortableResourcesRoot() + wxFILE_SEP_PATH + "modules";
        if (!wxDirExists(modulesRoot))
        {
            return;
        }

        wxString currentModulePath;
        wxGetEnv("PSModulePath", &currentModulePath);
        if (currentModulePath.Find(modulesRoot) == wxNOT_FOUND)
        {
            wxSetEnv("PSModulePath", modulesRoot + (currentModulePath.empty() ? wxString() : ";" + currentModulePath));
        }
    }

    bool PreparePowerShellDependencies(const ScriptEntry &script)
    {
        if (script.dependenciesPath.empty())
        {
            return true;
        }

        wxArrayString commands;
        wxString error;
        if (!ReadPowerShellToolCommands(script.dependenciesPath, commands, error))
        {
            wxMessageBox(error, "Run Script", wxOK | wxICON_ERROR, this);
            return false;
        }

        const wxString toolsRoot = GetPortableBinRoot();
        for (const auto &command : commands)
        {
            wxArrayString matches;
            if (wxDirExists(toolsRoot))
            {
                wxDir::GetAllFiles(toolsRoot, &matches, command, wxDIR_FILES | wxDIR_DIRS);
            }
            if (matches.empty())
            {
                wxMessageBox("Required PowerShell utility is missing: " + command +
                                 "\n\nRun build.cmd to install it into the portable release.",
                             "Run Script",
                             wxOK | wxICON_WARNING,
                             this);
                return false;
            }
        }
        return true;
    }

    void ApplyButtonStyle()
    {
        ApplyTheme();
    }

    void BuildUi()
    {
        auto *topSizer = new wxBoxSizer(wxHORIZONTAL);
        topSizer->Add(new wxStaticText(this, wxID_ANY, "Mode:"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
        Bind(wxEVT_SHOW, &MainFrame::OnMainFrameShow, this);

        wxArrayString modes;
        modes.Add("Sequential");
        modes.Add("Parallel");

        m_modeCombo = new AccentComboBox(this, wxID_ANY, modes, "Parallel", true, wxSize(100, -1));
        topSizer->Add(m_modeCombo, 0, wxRIGHT, 12);

        wxArrayString targetLangOptions;
        wxArrayString sourceLangOptions;
        sourceLangOptions.Add("Auto");
        for (const char *lang : {"RU", "UK", "EN", "DE", "FR", "ES", "IT", "PT", "PL", "TR", "JA", "KO", "ZH", "AR", "NL"})
        {
            targetLangOptions.Add(lang);
            sourceLangOptions.Add(lang);
        }

        // No labels here -- the arrow between the two combos is meant to read as
        // "translate FROM source TO target" on its own; SetToolTip fills in for
        // accessibility without spending permanent layout space on text.
        m_sourceLangCombo = new AccentComboBox(this, wxID_ANY, sourceLangOptions, "Auto", false,
                                                wxSize(kCompactComboWidth, kCompactControlHeight));
        m_sourceLangCombo->SetToolTip("Source language");
        topSizer->Add(m_sourceLangCombo, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

        topSizer->Add(new wxStaticText(this, wxID_ANY, wxString(wxUniChar(0x2192))), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

        m_targetLangCombo = new AccentComboBox(this, wxID_ANY, targetLangOptions, "RU", false,
                                                wxSize(kCompactComboWidth, kCompactControlHeight));
        m_targetLangCombo->SetToolTip("Target language");
        topSizer->Add(m_targetLangCombo, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);

        const wxFont iconFont(wxFontInfo(14).FaceName("Segoe MDL2 Assets"));

        auto *runBtn = new AccentButton(this, wxID_ANY, wxString(wxUniChar(0xF5B0)), wxDefaultPosition, wxSize(38, 30), true);
        runBtn->SetFont(iconFont);
        runBtn->SetToolTip("Run SRTranslate");
        topSizer->Add(runBtn, 0, wxRIGHT, 4);

        auto *stopBtn = new AccentButton(this, wxID_ANY, wxString(wxUniChar(0xE73B)), wxDefaultPosition, wxSize(38, 30), true);
        stopBtn->SetFont(iconFont);
        stopBtn->SetToolTip("Stop SRTranslate");
        topSizer->Add(stopBtn, 0, wxRIGHT, 12);

        // Occupies the same stretch space a plain AddStretchSpacer(1) used to: it grows and
        // shrinks with the window, but stays invisible until a run is in progress.
        m_progressBar = new AccentProgressBar(this, wxID_ANY);
        topSizer->Add(m_progressBar, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);

        auto *consoleBtn = new AccentButton(this, wxID_ANY, wxString(wxUniChar(0xE756)), wxDefaultPosition, wxSize(38, 30), true);
        consoleBtn->SetFont(iconFont);
        consoleBtn->SetToolTip("Show/hide console");
        topSizer->Add(consoleBtn, 0, wxRIGHT, 4);

        auto *settingsBtn = new AccentButton(this, wxID_ANY, wxString(wxUniChar(0xE700)), wxDefaultPosition, wxSize(38, 30), true);
        settingsBtn->SetFont(iconFont);
        settingsBtn->SetToolTip("Interface settings");
        topSizer->Add(settingsBtn, 0, wxRIGHT, 12);

        m_iconButtons = {runBtn, stopBtn, consoleBtn, settingsBtn};

        // Horizontal row below the toolbar: file list + settings drawer, side by side. Kept
        // as its own sizer (rather than nesting the file list under the toolbar's sizer) so
        // the settings panel sliding open only ever squeezes this row, never the toolbar
        // above it -- the toolbar keeps its full width and vertical position regardless of
        // whether the drawer is open, closed, or mid-animation.
        m_layoutSizer = new wxBoxSizer(wxHORIZONTAL);

        m_filesList = new wxDataViewListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                             wxDV_MULTIPLE | wxBORDER_NONE);
        m_fileColumn = m_filesList->AppendIconTextColumn("File", wxDATAVIEW_CELL_INERT, 400, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        m_fileColumn->SetMinWidth(kFileColumnMinWidth);
        // Custom renderer (not AppendTextColumn) so this column can show either plain status
        // text or a progress bar for the same row -- see StatusCellRenderer/RefreshList().
        m_statusCellRenderer = new StatusCellRenderer();
        m_statusColumn = new wxDataViewColumn("Status", m_statusCellRenderer, 1, kSideColumnWidth, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE);
        m_filesList->AppendColumn(m_statusColumn, "string");

        m_layoutSizer->Add(m_filesList, 1, wxEXPAND | wxLEFT | wxBOTTOM, 10);
        m_filesList->Bind(wxEVT_SIZE, &MainFrame::OnFilesListSize, this);

        // Same sizer slot as m_filesList, same flags -- only one of the two is ever shown
        // at a time (see UpdateEmptyListHint), so whichever is visible gets the full slot.
        m_emptyListHint = new EmptyListHint(this, wxID_ANY);
        m_emptyListHint->OnActivate = [this]() { OnBrowseForFiles(); };
        m_layoutSizer->Add(m_emptyListHint, 1, wxEXPAND | wxLEFT | wxBOTTOM, 10);
        m_layoutSizer->Show(m_emptyListHint, false);

        m_settingsPanel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(0, -1));
        m_settingsPanel->SetMinSize(wxSize(0, -1));
        auto *settingsSizer = new wxBoxSizer(wxVERTICAL);

        // Vertical gaps between rows are explicit AddSpacer() calls (kSettingsRowGap within a
        // block, kSettingsBlockGap between blocks -- see the member declarations above) rather
        // than baked into each row's own wxBOTTOM border, since a border can't differ from the
        // next row's wxTOP in a single Add() call. Only wxLEFT | wxRIGHT (and wxTOP on the very
        // first row) belong on the rows themselves.
        m_roundCornersCheck = new AccentCheckBox(m_settingsPanel, wxID_ANY, "Round corners");
        m_roundCornersCheck->SetToolTip("Round the corners of buttons and input fields");
        settingsSizer->Add(m_roundCornersCheck, 0, wxLEFT | wxRIGHT | wxTOP, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);

        m_alternateRowsCheck = new AccentCheckBox(m_settingsPanel, wxID_ANY, "Alternate row colors");
        m_alternateRowsCheck->SetValue(false);
        m_alternateRowsCheck->SetToolTip("Alternate row background color in the file list");
        settingsSizer->Add(m_alternateRowsCheck, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);

        auto *batchSizeSizer = new wxBoxSizer(wxHORIZONTAL);
        m_batchSizeField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "10", wxTE_PROCESS_ENTER | wxTE_CENTER);
        m_batchSizeField->SetMinSize(wxSize(kCompactControlWidth, kCompactControlHeight));
        batchSizeSizer->Add(m_batchSizeField, 0, wxALIGN_CENTER_VERTICAL);
        auto *batchSizeLabel = new wxStaticText(m_settingsPanel, wxID_ANY, "Batch size");
        batchSizeLabel->SetToolTip("Number of files processed in parallel in Parallel mode");
        batchSizeSizer->Add(batchSizeLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
        settingsSizer->Add(batchSizeSizer, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsBlockGap);

        // SRTranslate settings.ini fields -- see the block comment on the member declarations
        // above for how this app's own settings.ini doubles as the script's config file.
        auto *blockSizeSizer = new wxBoxSizer(wxHORIZONTAL);
        m_blockSizeField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "100", wxTE_PROCESS_ENTER | wxTE_CENTER);
        m_blockSizeField->SetMinSize(wxSize(kCompactControlWidth, kCompactControlHeight));
        blockSizeSizer->Add(m_blockSizeField, 0, wxALIGN_CENTER_VERTICAL);
        auto *blockSizeLabel = new wxStaticText(m_settingsPanel, wxID_ANY, "Block size");
        blockSizeLabel->SetToolTip("Number of subtitle lines translated per request");
        blockSizeSizer->Add(blockSizeLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
        settingsSizer->Add(blockSizeSizer, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);

        auto *retryDelaySizer = new wxBoxSizer(wxHORIZONTAL);
        m_retryDelayField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "15", wxTE_PROCESS_ENTER | wxTE_CENTER);
        m_retryDelayField->SetMinSize(wxSize(kCompactControlWidth, kCompactControlHeight));
        retryDelaySizer->Add(m_retryDelayField, 0, wxALIGN_CENTER_VERTICAL);
        auto *retryDelayLabel = new wxStaticText(m_settingsPanel, wxID_ANY, "Retry delay");
        retryDelayLabel->SetToolTip("Seconds to wait before retrying after a server error");
        retryDelaySizer->Add(retryDelayLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
        settingsSizer->Add(retryDelaySizer, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);

        auto *maxRetriesSizer = new wxBoxSizer(wxHORIZONTAL);
        m_maxRetriesField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "5", wxTE_PROCESS_ENTER | wxTE_CENTER);
        m_maxRetriesField->SetMinSize(wxSize(kCompactControlWidth, kCompactControlHeight));
        maxRetriesSizer->Add(m_maxRetriesField, 0, wxALIGN_CENTER_VERTICAL);
        auto *maxRetriesLabel = new wxStaticText(m_settingsPanel, wxID_ANY, "Max retries");
        maxRetriesLabel->SetToolTip("Retry attempts per model before switching to the next agent");
        maxRetriesSizer->Add(maxRetriesLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
        settingsSizer->Add(maxRetriesSizer, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsBlockGap);

        // Output folder -- styled like an agent's API row (checkbox + dynamic-width field +
        // browse button) but with no label, since the checkbox itself is the label here.
        // Unchecked (the default) leaves the field showing the placeholder text below and
        // disabled; checking it clears the field and enables it for a typed or browsed path
        // (see OnOutputFolderEnabledChanged()).
        auto *outputFolderSizer = new wxBoxSizer(wxHORIZONTAL);
        m_outputFolderCheck = new AccentCheckBox(m_settingsPanel, wxID_ANY, "");
        m_outputFolderCheck->SetToolTip("Activate alternative path for output files");
        outputFolderSizer->Add(m_outputFolderCheck, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
        m_outputFolderField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "Put files in same folder");
        m_outputFolderField->SetToolTip("Type absolute or relative path (relative is resolved against each translated file's own folder)");
        outputFolderSizer->Add(m_outputFolderField, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        m_outputFolderBrowseBtn = new AccentButton(m_settingsPanel, wxID_ANY, wxString(wxUniChar(0xE838)), wxDefaultPosition, wxSize(30, 24), true);
        m_outputFolderBrowseBtn->SetFont(iconFont);
        m_outputFolderBrowseBtn->SetToolTip("Select folder for output files");
        outputFolderSizer->Add(m_outputFolderBrowseBtn, 0, wxALIGN_CENTER_VERTICAL);
        settingsSizer->Add(outputFolderSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsBlockGap);
        m_iconButtons.push_back(m_outputFolderBrowseBtn);
        m_outputFolderField->Enable(false);
        m_outputFolderBrowseBtn->Enable(false);

        // Prompt -- the editable role part of the translation prompt, passed to the AI agents
        // (GEMINI/GPT/CLAUDE/CUSTOM) ahead of their hardcoded technical rules; DeepL/Google
        // ignore it. Reset restores kDefaultPrompt.
        auto *promptLabel = new wxStaticText(m_settingsPanel, wxID_ANY, "Prompt");
        promptLabel->SetToolTip("Role/instructions for AI translators (Gemini, GPT, Claude, Custom). "
                                "Technical rules (line count, line-break markers) are added automatically.");
        settingsSizer->Add(promptLabel, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);
        m_promptField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, kDefaultPrompt, wxTE_MULTILINE);
        m_promptField->SetMinSize(wxSize(-1, 100));
        m_promptField->SetToolTip("Free-form prompt for AI translators");
        settingsSizer->Add(m_promptField, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);
        m_promptResetBtn = new AccentButton(m_settingsPanel, wxID_ANY, "Reset", wxDefaultPosition, wxSize(70, 24));
        m_promptResetBtn->SetToolTip("Reset prompt to default");
        settingsSizer->Add(m_promptResetBtn, 0, wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsBlockGap);
        m_buttons.push_back(m_promptResetBtn);

        const wxArrayString agentOptions = AllAgentTranslatorOptions();

        // Three agent slots, each an identical Agent/API/Model block -- see the member
        // declaration comment above for why Model/API are keyed by translator, not by slot.
        // The 2nd/3rd slots additionally get an on/off checkbox (enableCheck) gating their
        // API/Model rows -- every slot (including the 1st, always-on one) gets its own
        // apiBlockOut/modelBlockOut/slotContainerOut now, since which rows a slot needs also
        // depends on its currently-selected translator (see UpdateAgentSlotVisibility()), not
        // just on the opt-in checkbox. A null enableCheck just means "always enabled".
        struct AgentSlotUi
        {
            const char *label;
            AccentComboBox **agentCombo;
            AccentComboBox **urlField;
            wxHyperlinkCtrl **apiLink;
            AccentTextCtrl **apiField;
            AccentButton **apiBrowseBtn;
            AccentComboBox **modelCombo;
            wxString *currentTranslator;
            AccentCheckBox **enableCheck;
            wxSizer **urlBlockOut;
            wxSizer **apiBlockOut;
            wxSizer **modelBlockOut;
            wxSizer **slotContainerOut;
        };
        const AgentSlotUi agentSlots[] = {
            {"1st agent", &m_agent1Combo, &m_urlField1, &m_apiLink1, &m_apiField1, &m_apiBrowseBtn1, &m_model1Combo, &m_currentAgentTranslator1,
             nullptr, &m_agent1UrlBlock, &m_agent1ApiBlock, &m_agent1ModelBlock, &m_agent1SlotContainer},
            {"2nd agent", &m_agent2Combo, &m_urlField2, &m_apiLink2, &m_apiField2, &m_apiBrowseBtn2, &m_model2Combo, &m_currentAgentTranslator2,
             &m_agent2EnableCheck, &m_agent2UrlBlock, &m_agent2ApiBlock, &m_agent2ModelBlock, &m_agent2SlotContainer},
            {"3rd agent", &m_agent3Combo, &m_urlField3, &m_apiLink3, &m_apiField3, &m_apiBrowseBtn3, &m_model3Combo, &m_currentAgentTranslator3,
             &m_agent3EnableCheck, &m_agent3UrlBlock, &m_agent3ApiBlock, &m_agent3ModelBlock, &m_agent3SlotContainer},
        };
        for (const auto &slot : agentSlots)
        {
            auto *slotContainer = new wxBoxSizer(wxVERTICAL);

            auto *agentSizer = new wxBoxSizer(wxHORIZONTAL);
            if (slot.enableCheck != nullptr)
            {
                *slot.enableCheck = new AccentCheckBox(m_settingsPanel, wxID_ANY, "");
                agentSizer->Add(*slot.enableCheck, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
            }
            agentSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, slot.label), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
            *slot.agentCombo = new AccentComboBox(m_settingsPanel, wxID_ANY, agentOptions, *slot.currentTranslator, true);
            agentSizer->Add(*slot.agentCombo, 1, wxALIGN_CENTER_VERTICAL | wxEXPAND);
            slotContainer->Add(agentSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);

            // urlBlock/apiBlock/modelBlock each bundle their own lead-in gap with the row
            // itself, so hiding the block (UpdateAgentSlotVisibility) collapses that gap too
            // instead of leaving a hole where the hidden row used to be. Field order within a
            // slot is Agent, URL, API, Model -- URL only shown for CUSTOM (TranslatorNeedsUrl()).
            auto *urlBlock = new wxBoxSizer(wxVERTICAL);
            urlBlock->AddSpacer(kSettingsRowGap);
            auto *urlRowSizer = new wxBoxSizer(wxHORIZONTAL);
            urlRowSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, "URL"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
            // Editable, not read-only: a couple of known aggregators are pickable from the
            // dropdown, but any other OpenAI-compatible endpoint can still be typed by hand.
            *slot.urlField = new AccentComboBox(m_settingsPanel, wxID_ANY, CustomUrlPresetOptions(), m_customUrl, false);
            (*slot.urlField)->SetToolTip("Endpoint base URL requests are sent to -- the base path only, "
                                        "without /chat/completions (e.g. https://api.aitunnel.ru/v1, "
                                        "not https://api.aitunnel.ru/v1/chat/completions)");
            urlRowSizer->Add(*slot.urlField, 1, wxALIGN_CENTER_VERTICAL | wxEXPAND);
            urlBlock->Add(urlRowSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);
            slotContainer->Add(urlBlock, 0, wxEXPAND);
            if (slot.urlBlockOut != nullptr)
            {
                *slot.urlBlockOut = urlBlock;
            }

            auto *apiBlock = new wxBoxSizer(wxVERTICAL);
            apiBlock->AddSpacer(kSettingsRowGap);
            auto *apiRowSizer = new wxBoxSizer(wxHORIZONTAL);
            *slot.apiLink = new wxHyperlinkCtrl(m_settingsPanel, wxID_ANY, "API",
                                                ApiKeyUrlForTranslator(*slot.currentTranslator));
            (*slot.apiLink)->SetToolTip("Get an API key for the selected translator");
            apiRowSizer->Add(*slot.apiLink, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
            *slot.apiField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "", wxTE_CENTER);
            apiRowSizer->Add(*slot.apiField, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
            *slot.apiBrowseBtn = new AccentButton(m_settingsPanel, wxID_ANY, wxString(wxUniChar(0xE838)), wxDefaultPosition, wxSize(30, 24), true);
            (*slot.apiBrowseBtn)->SetFont(iconFont);
            (*slot.apiBrowseBtn)->SetToolTip("Load API key(s) from a text file");
            apiRowSizer->Add(*slot.apiBrowseBtn, 0, wxALIGN_CENTER_VERTICAL);
            apiBlock->Add(apiRowSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);
            slotContainer->Add(apiBlock, 0, wxEXPAND);
            m_iconButtons.push_back(*slot.apiBrowseBtn);
            if (slot.apiBlockOut != nullptr)
            {
                *slot.apiBlockOut = apiBlock;
            }

            auto *modelBlock = new wxBoxSizer(wxVERTICAL);
            modelBlock->AddSpacer(kSettingsRowGap);
            auto *modelRowSizer = new wxBoxSizer(wxHORIZONTAL);
            modelRowSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, "Model"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
            // Editable (not read-only): fetched models are still pickable from the dropdown,
            // but a model can always be typed by hand too -- the only option for CUSTOM, whose
            // endpoint may not expose a models listing at all (see list_custom_models.py).
            *slot.modelCombo = new AccentComboBox(m_settingsPanel, wxID_ANY, wxArrayString(), ModelStateFor(*slot.currentTranslator), false);
            modelRowSizer->Add(*slot.modelCombo, 1, wxALIGN_CENTER_VERTICAL | wxEXPAND);
            modelBlock->Add(modelRowSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);
            slotContainer->Add(modelBlock, 0, wxEXPAND);
            if (slot.modelBlockOut != nullptr)
            {
                *slot.modelBlockOut = modelBlock;
            }

            // The gap *between* agent slots -- kSettingsBlockGap, same as between any other two
            // settings blocks in this drawer now.
            settingsSizer->Add(slotContainer, 0, wxEXPAND | wxBOTTOM, kSettingsBlockGap);
            if (slot.slotContainerOut != nullptr)
            {
                *slot.slotContainerOut = slotContainer;
            }
        }

        // Log file settings -- persisted to settings.ini's own SYSTEM section (see SaveSettings/
        // LoadSettings) purely for SRTranslate.py to read at run time so it can maintain one
        // shared log across invocations; the form itself doesn't use these values.
        auto *logFileSizer = new wxBoxSizer(wxHORIZONTAL);
        logFileSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, "Log file"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
        m_logFileField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "log.log", wxTE_PROCESS_ENTER);
        logFileSizer->Add(m_logFileField, 1, wxALIGN_CENTER_VERTICAL | wxEXPAND);
        settingsSizer->Add(logFileSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);
        settingsSizer->AddSpacer(kSettingsRowGap);

        auto *logSizeSizer = new wxBoxSizer(wxHORIZONTAL);
        logSizeSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, "Log size"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
        m_logSizeField = new AccentTextCtrl(m_settingsPanel, wxID_ANY, "10000000", wxTE_PROCESS_ENTER);
        logSizeSizer->Add(m_logSizeField, 1, wxALIGN_CENTER_VERTICAL | wxEXPAND);
        settingsSizer->Add(logSizeSizer, 0, wxEXPAND | wxLEFT | wxRIGHT, 14);

        // Footer, pinned to the bottom of the panel by the stretch spacer below -- that spacer
        // absorbs whatever extra height the panel has (see m_layoutSizer's wxEXPAND on
        // m_settingsPanel, which stretches it to the full window height), so the footer sits
        // right above the bottom edge in a tall window. The fixed kSettingsBlockGap ahead of it
        // guarantees the same minimum gap from the row above as between any other two settings
        // blocks; once the window gets short enough that the stretch spacer has collapsed to 0
        // and even that fixed gap can't fully fit, the footer clips at the panel's bottom edge
        // exactly like any other row would, rather than floating on top of the rows above it.
        settingsSizer->AddSpacer(kSettingsBlockGap);
        settingsSizer->AddStretchSpacer(1);
        // Version (kAppVersion) sits on the same row as the author credit -- left-aligned
        // (the row's own natural/default alignment), while author stays right-aligned as
        // before; the stretch spacer between them is what pushes author all the way right
        // while version stays put on the left edge.
        auto *footerSizer = new wxBoxSizer(wxHORIZONTAL);
        footerSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, wxString("ver. ") + kAppVersion), 0, wxALIGN_CENTER_VERTICAL);
        footerSizer->AddStretchSpacer(1);
        auto *authorSizer = new wxBoxSizer(wxHORIZONTAL);
        authorSizer->Add(new wxStaticText(m_settingsPanel, wxID_ANY, "author: "), 0, wxALIGN_CENTER_VERTICAL);
        m_authorLink = new wxHyperlinkCtrl(m_settingsPanel, wxID_ANY, "chirick", "https://github.com/chirick86");
        authorSizer->Add(m_authorLink, 0, wxALIGN_CENTER_VERTICAL);
        footerSizer->Add(authorSizer, 0, wxALIGN_CENTER_VERTICAL);
        settingsSizer->Add(footerSizer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);

        m_settingsPanel->SetSizer(settingsSizer);

        // UpdateAgentSlotVisibility() needs m_settingsPanel->GetSizer() to already be set (it
        // Show()/Hide()s items inside it), so this has to come after SetSizer() above.
        RefreshAgentAvailability();
        RefreshAllAgentFieldsFromState();
        UpdateAgentSlotVisibility();

        // Docked bottom console panel: collapsed to 0 height at startup, slid open by
        // consoleBtn via the same timer-stepped animation used for the settings drawer.
        // Colors are left unset here -- ApplyTheme(), called right below, paints it to
        // match the current light/dark theme and keeps it in sync on theme changes.
        m_consolePanel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 0));
        m_consolePanel->SetMinSize(wxSize(-1, 0));
        m_consoleContent = new wxPanel(m_consolePanel, wxID_ANY);

        auto *consoleSizer = new wxBoxSizer(wxVERTICAL);
        auto *consoleHeaderSizer = new wxBoxSizer(wxHORIZONTAL);
        auto *consoleTitle = new wxStaticText(m_consoleContent, wxID_ANY, "Console");
        consoleHeaderSizer->Add(consoleTitle, 0, wxALIGN_CENTER_VERTICAL | wxALL, 6);
        // Left-pointing "backspace" arrow, right next to the label instead of the far
        // right corner, centered against the label the same way it was before.
        auto *consoleClearBtn = new AccentButton(m_consoleContent, wxID_ANY, wxString(wxUniChar(0xE94F)), wxDefaultPosition, wxSize(30, 24), true);
        consoleClearBtn->SetFont(iconFont);
        consoleClearBtn->SetToolTip("Clear console");
        consoleHeaderSizer->Add(consoleClearBtn, 0, wxALIGN_CENTER_VERTICAL);
        consoleSizer->Add(consoleHeaderSizer, 0, wxEXPAND);
        m_iconButtons.push_back(consoleClearBtn);

        m_consoleText = new wxTextCtrl(m_consoleContent, wxID_ANY, wxString(), wxDefaultPosition, wxDefaultSize,
                                       wxTE_MULTILINE | wxTE_READONLY | wxTE_RICH2 | wxBORDER_NONE);
        m_consoleText->SetFont(wxFont(wxFontInfo(9).FaceName("Consolas")));
        consoleSizer->Add(m_consoleText, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 6);
        m_consoleContent->SetSizer(consoleSizer);
        m_consolePanel->Bind(wxEVT_SIZE, [this](wxSizeEvent &)
                             { LayoutConsoleContent(); });

        m_settingsSash = new ResizeSash(this, wxID_ANY, true);

        // contentColumnSizer stacks the file list above the console -- exactly the same
        // proportion-1-vs-proportion-0 priority relationship as before (console keeps its
        // requested height, the file list gives way). contentRowSizer then puts that whole
        // column alongside the settings drawer, so the drawer's priority (it keeps its
        // requested width, the column gives way) applies against BOTH the file list and the
        // console together, instead of just the file list -- the drawer now spans the column's
        // full height (file list + console combined) rather than sharing just the file list's
        // row. All of this is still plain nested sizers (no manually-positioned/overlapping
        // windows), so it reuses the two priority relationships that already worked rather
        // than needing any new painting/z-order machinery.
        auto *contentColumnSizer = new wxBoxSizer(wxVERTICAL);
        contentColumnSizer->Add(m_layoutSizer, 1, wxEXPAND);
        m_consoleSash = new ResizeSash(this, wxID_ANY, false);
        contentColumnSizer->Add(m_consoleSash, 0, wxEXPAND);
        contentColumnSizer->Add(m_consolePanel, 0, wxEXPAND);

        auto *contentRowSizer = new wxBoxSizer(wxHORIZONTAL);
        contentRowSizer->Add(contentColumnSizer, 1, wxEXPAND);
        contentRowSizer->Add(m_settingsSash, 0, wxEXPAND);
        contentRowSizer->Add(m_settingsPanel, 0, wxEXPAND);

        auto *rootSizer = new wxBoxSizer(wxVERTICAL);
        rootSizer->Add(topSizer, 0, wxEXPAND | wxALL, 10);
        rootSizer->Add(contentRowSizer, 1, wxEXPAND);
        SetSizer(rootSizer);
        ApplyTheme();

        // Dragging either sash only has an effect while its panel is open (otherwise there's
        // nothing to grow from 0) and updates both the live width/height and the remembered
        // "open" size together, so the drawer reopens at the size it was last dragged to.
        m_settingsSash->OnDrag = [this](int delta)
        {
            if (!m_settingsOpen)
            {
                return;
            }
            m_settingsWidth = std::clamp(m_settingsWidth - delta, kSettingsMinWidth, kSettingsMaxWidth);
            m_settingsOpenWidth = m_settingsWidth;
            m_settingsPanel->SetMinSize(wxSize(m_settingsWidth, -1));
            Layout();
        };
        m_consoleSash->OnDrag = [this](int delta)
        {
            if (!m_consoleOpen)
            {
                return;
            }
            m_consoleHeight = std::clamp(m_consoleHeight - delta, kConsoleMinHeight, kConsoleMaxHeight);
            m_consoleOpenHeight = m_consoleHeight;
            m_consolePanel->SetMinSize(wxSize(-1, m_consoleHeight));
            Layout();
            LayoutConsoleContent();
        };

        runBtn->Bind(wxEVT_BUTTON, &MainFrame::OnRunScript, this);
        stopBtn->Bind(wxEVT_BUTTON, &MainFrame::OnStopScript, this);
        consoleBtn->Bind(wxEVT_BUTTON, &MainFrame::OnConsoleToggle, this);
        consoleClearBtn->Bind(wxEVT_BUTTON, &MainFrame::OnConsoleClear, this);
        settingsBtn->Bind(wxEVT_BUTTON, &MainFrame::OnSettingsToggle, this);
        m_alternateRowsCheck->Bind(wxEVT_CHECKBOX, &MainFrame::OnAlternateRowsChanged, this);
        m_roundCornersCheck->Bind(wxEVT_CHECKBOX, &MainFrame::OnButtonStyleChanged, this);
        m_agent1Combo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAgent1Changed, this);
        m_agent2Combo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAgent2Changed, this);
        m_agent3Combo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAgent3Changed, this);
        m_agent2EnableCheck->Bind(wxEVT_CHECKBOX, &MainFrame::OnAgentEnabledChanged, this);
        m_agent3EnableCheck->Bind(wxEVT_CHECKBOX, &MainFrame::OnAgentEnabledChanged, this);
        m_outputFolderCheck->Bind(wxEVT_CHECKBOX, &MainFrame::OnOutputFolderEnabledChanged, this);
        m_outputFolderBrowseBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            BrowseOutputFolderInto(m_outputFolderField);
            SaveSettings();
        });
        m_outputFolderField->BindKillFocus([this]() { SaveSettings(); });
        m_promptField->BindKillFocus([this]() { SaveSettings(); });
        m_promptResetBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            m_promptField->ChangeValue(kDefaultPrompt);
            SaveSettings();
        });
        m_apiBrowseBtn1->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            BrowseApiKeyFileInto(m_apiField1);
            MaybeRefreshModelsFor(m_currentAgentTranslator1, m_apiField1->GetValue(), m_urlField1->GetValue());
            SaveSettings();
        });
        m_apiBrowseBtn2->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            BrowseApiKeyFileInto(m_apiField2);
            MaybeRefreshModelsFor(m_currentAgentTranslator2, m_apiField2->GetValue(), m_urlField2->GetValue());
            SaveSettings();
        });
        m_apiBrowseBtn3->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            BrowseApiKeyFileInto(m_apiField3);
            MaybeRefreshModelsFor(m_currentAgentTranslator3, m_apiField3->GetValue(), m_urlField3->GetValue());
            SaveSettings();
        });
        // Manually-typed key edits: re-check once the field's edit is committed (focus leaves
        // it) rather than per keystroke -- MaybeRefreshModelsFor no-ops if the value didn't
        // actually change since the last fetch. SaveSettings() itself is just as cheap to call
        // unconditionally here (see the class comment on it) as it would be to track "did this
        // one field actually change" separately.
        m_apiField1->BindKillFocus([this]() { MaybeRefreshModelsFor(m_currentAgentTranslator1, m_apiField1->GetValue(), m_urlField1->GetValue()); SaveSettings(); });
        m_apiField2->BindKillFocus([this]() { MaybeRefreshModelsFor(m_currentAgentTranslator2, m_apiField2->GetValue(), m_urlField2->GetValue()); SaveSettings(); });
        m_apiField3->BindKillFocus([this]() { MaybeRefreshModelsFor(m_currentAgentTranslator3, m_apiField3->GetValue(), m_urlField3->GetValue()); SaveSettings(); });
        // URL only matters for CUSTOM, but an edit there can change the fetched model list just
        // like an API key edit does (see MaybeRefreshModelsFor()) -- e.g. switching from
        // aitunnel.ru's endpoint to airouter.io's with the same key. Editable AccentComboBox
        // (see BuildUi()): picking a preset from the dropdown fires wxEVT_COMBOBOX without
        // moving focus away (ChooseValue() re-focuses the same control), so that needs its own
        // bind alongside BindKillFocus -- otherwise picking a preset wouldn't refresh anything
        // until the user happened to click elsewhere afterwards.
        m_urlField1->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &) { MaybeRefreshModelsFor(m_currentAgentTranslator1, m_apiField1->GetValue(), m_urlField1->GetValue()); SaveSettings(); });
        m_urlField2->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &) { MaybeRefreshModelsFor(m_currentAgentTranslator2, m_apiField2->GetValue(), m_urlField2->GetValue()); SaveSettings(); });
        m_urlField3->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &) { MaybeRefreshModelsFor(m_currentAgentTranslator3, m_apiField3->GetValue(), m_urlField3->GetValue()); SaveSettings(); });
        m_urlField1->BindKillFocus([this]() { MaybeRefreshModelsFor(m_currentAgentTranslator1, m_apiField1->GetValue(), m_urlField1->GetValue()); SaveSettings(); });
        m_urlField2->BindKillFocus([this]() { MaybeRefreshModelsFor(m_currentAgentTranslator2, m_apiField2->GetValue(), m_urlField2->GetValue()); SaveSettings(); });
        m_urlField3->BindKillFocus([this]() { MaybeRefreshModelsFor(m_currentAgentTranslator3, m_apiField3->GetValue(), m_urlField3->GetValue()); SaveSettings(); });

        // Every other settings-panel/toolbar control also persists immediately on change --
        // matches the API fields/agent combos above, so the ini stays in sync with the form at
        // all times rather than only at close (see SaveSettings()'s own class comment). The
        // file list is the one deliberate exception (never persisted at all, by design -- see
        // SaveSettings()).
        m_modeCombo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAnySettingChanged, this);
        m_sourceLangCombo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAnySettingChanged, this);
        m_targetLangCombo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAnySettingChanged, this);
        // Both are editable (free-typed language codes, not just picked from the dropdown --
        // see BuildUi() above), so also catch a typed value that's committed by blur rather
        // than by picking an item from the list.
        m_sourceLangCombo->BindKillFocus([this]() { SaveSettings(); });
        m_targetLangCombo->BindKillFocus([this]() { SaveSettings(); });
        m_model1Combo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAnySettingChanged, this);
        m_model2Combo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAnySettingChanged, this);
        m_model3Combo->Bind(wxEVT_COMBOBOX, &MainFrame::OnAnySettingChanged, this);
        // Now editable (see BuildUi()) so a model name can always be typed by hand -- also
        // catch a typed value committed by blur rather than picked from the dropdown.
        m_model1Combo->BindKillFocus([this]() { SaveSettings(); });
        m_model2Combo->BindKillFocus([this]() { SaveSettings(); });
        m_model3Combo->BindKillFocus([this]() { SaveSettings(); });
        m_batchSizeField->BindKillFocus([this]() { SaveSettings(); });
        m_blockSizeField->BindKillFocus([this]() { SaveSettings(); });
        m_retryDelayField->BindKillFocus([this]() { SaveSettings(); });
        m_maxRetriesField->BindKillFocus([this]() { SaveSettings(); });
        m_logFileField->BindKillFocus([this]() { SaveSettings(); });
        m_logSizeField->BindKillFocus([this]() { SaveSettings(); });

        m_filesList->Bind(wxEVT_KEY_DOWN, &MainFrame::OnFilesListKeyDown, this);
    }

    wxIcon GetFileIcon(const wxFileName &fileName) const
    {
        wxFileIconsTable *iconsTable = wxTheFileIconsTable;
        const int iconId = iconsTable->GetIconID(fileName.GetExt().Lower());
        return iconsTable->GetSmallImageList()->GetIcon(iconId);
    }

    void RefreshList()
    {
        m_filesList->DeleteAllItems();
        for (const auto &entry : m_files)
        {
            const wxFileName fileName(entry.path);
            const wxIcon icon = GetFileIcon(fileName);

            wxVariant fileVariant;
            fileVariant << wxDataViewIconText(fileName.GetFullName(), icon);

            wxVector<wxVariant> row;
            row.push_back(fileVariant);
            row.push_back(wxVariant(EncodeStatusCellValue(entry)));
            m_filesList->AppendItem(row);
        }
        UpdateEmptyListHint();
    }

    wxString ResolveIniPath()
    {
        if (!m_iniPath.empty())
        {
            return m_iniPath;
        }

        const wxString exePath = wxStandardPaths::Get().GetExecutablePath();
        wxFileName exeFile(exePath);
        m_iniPath = exeFile.GetPathWithSep() + "settings.ini";
        return m_iniPath;
    }

    // Rewrites the whole ini from the settings panel/toolbar's current live state. Bound to
    // every one of those controls' own "committed a change" event (see BuildUi()) so the ini
    // stays in sync with the form immediately, not just when the window closes (OnClose calls
    // this too, but only as a final catch-all) -- the one deliberate exception is the file
    // list, which is never persisted at all (see the comment further down in this function).
    // DeleteAll()+rewrite is simple and cheap enough (a handful of keys) that there's no need
    // to track which single field actually changed before deciding to save.
    void SaveSettings()
    {
        const wxString iniPath = ResolveIniPath();
        wxFileConfig cfg("c_forms_test", "", iniPath, "", wxCONFIG_USE_LOCAL_FILE);

        cfg.DeleteAll();
        cfg.Write("UI/Mode", m_modeCombo->GetValue());
        cfg.Write("UI/RoundCorners", m_roundCorners);
        cfg.Write("UI/AlternateRows", m_alternateRowsCheck->GetValue());
        cfg.Write("UI/BatchSize", static_cast<long>(GetBatchSize()));

        // SRTranslate settings.ini -- see the block comment on the member declarations for why
        // this app's own settings.ini also carries these sections.
        cfg.Write("SETTINGS/block_size", m_blockSizeField->GetValue());
        cfg.Write("SETTINGS/source_lang", m_sourceLangCombo->GetValue());
        cfg.Write("SETTINGS/target_lang", m_targetLangCombo->GetValue());
        // Same present-means-on convention as agent2/agent3 below: omitting the key entirely
        // when the checkbox is off is what tells SRTranslate.py to keep writing next to each
        // input file, rather than writing an empty/placeholder path into the ini.
        const bool outputFolderEnabled = m_outputFolderCheck->GetValue();
        if (outputFolderEnabled)
        {
            cfg.Write("SETTINGS/output_folder", m_outputFolderField->GetValue());
        }
        // Written unconditionally (unlike the key above) so the path survives the checkbox
        // being off -- this is what OnOutputFolderEnabledChanged()/LoadSettings() restore from
        // when the box is checked again, distinct from the Python-facing key above which must
        // stay absent whenever the box is unchecked.
        cfg.Write("SETTINGS/output_folder_path", outputFolderEnabled ? m_outputFolderField->GetValue() : m_outputFolderSavedPath);
        // agent2/agent3 are opt-in (see UpdateAgentSlotVisibility) -- omitting the key entirely
        // when a slot's checkbox is off is what tells SRTranslate.py's agent(\d+) scan not to
        // use that translator as a fallback at all, rather than just disabling it in the UI.
        cfg.Write("SETTINGS/agent1", m_agent1Combo->GetValue());
        if (m_agent2EnableCheck->GetValue())
        {
            cfg.Write("SETTINGS/agent2", m_agent2Combo->GetValue());
            if (m_agent3EnableCheck->GetValue())
            {
                cfg.Write("SETTINGS/agent3", m_agent3Combo->GetValue());
            }
        }

        cfg.Write("SYSTEM/retry_delay", m_retryDelayField->GetValue());
        cfg.Write("SYSTEM/max_retries", m_maxRetriesField->GetValue());
        cfg.Write("SYSTEM/logfile", m_logFileField->GetValue());
        cfg.Write("SYSTEM/logsize", m_logSizeField->GetValue());

        SyncAllAgentFieldsToState();
        cfg.Write("MODELS/gemini", m_geminiModel);
        cfg.Write("MODELS/gpt", m_gptModel);
        cfg.Write("MODELS/claude", m_claudeModel);
        cfg.Write("MODELS/deepl", m_deeplModel);
        cfg.Write("MODELS/custom", m_customModel);
        cfg.Write("KEYS/gemini_api", m_geminiApi);
        cfg.Write("KEYS/gpt_api", m_gptApi);
        cfg.Write("KEYS/claude_api", m_claudeApi);
        cfg.Write("KEYS/deepl_api", m_deeplApi);
        cfg.Write("KEYS/custom_api", m_customApi);
        cfg.Write("CUSTOM/url", m_customUrl);
        // wxFileConfig escapes newlines/backslashes/quotes on write (\n, \\, \"); SRTranslate.py
        // undoes the same escaping in unescape_wx_value() when reading it back.
        cfg.Write("PROMPT/prompt", m_promptField->GetValue());

        // The file list is deliberately never persisted -- every launch starts from a clean,
        // empty window rather than restoring whatever was queued up last time.

        cfg.Write("Window/Maximized", IsMaximized());
        if (!IsMaximized())
        {
            // Only saved while in the normal (non-maximized) state, so a maximized window
            // never clobbers the last known "restored" geometry with its full-screen rect.
            const wxRect windowRect = GetRect();
            cfg.Write("Window/X", windowRect.GetX());
            cfg.Write("Window/Y", windowRect.GetY());
            cfg.Write("Window/Width", windowRect.GetWidth());
            cfg.Write("Window/Height", windowRect.GetHeight());
        }

        cfg.Write("Panels/SettingsWidth", static_cast<long>(m_settingsOpenWidth));
        cfg.Write("Panels/ConsoleHeight", static_cast<long>(m_consoleOpenHeight));

        cfg.Flush();
    }

    void LoadSettings()
    {
        const wxString iniPath = ResolveIniPath();
        wxFileConfig cfg("c_forms_test", "", iniPath, "", wxCONFIG_USE_LOCAL_FILE);

        wxString mode;
        if (cfg.Read("UI/Mode", &mode) && m_modeCombo->FindString(mode) != wxNOT_FOUND)
        {
            m_modeCombo->SetValue(mode);
        }

        bool alternateRows = false;
        cfg.Read("UI/AlternateRows", &alternateRows, false);
        m_alternateRowsCheck->SetValue(alternateRows);
        ApplyAlternateRowsStyle(alternateRows);

        long roundCorners = 1;
        if (!cfg.Read("UI/RoundCorners", &roundCorners))
        {
            long oldModernButtons = 1;
            if (cfg.Read("UI/ModernButtons", &oldModernButtons))
            {
                roundCorners = oldModernButtons == 0 ? 1 : 0;
            }
        }
        m_roundCorners = roundCorners != 0;
        m_roundCornersCheck->SetValue(m_roundCorners);
        ApplyButtonStyle();

        wxString batchSizeText;
        if (m_batchSizeField != nullptr && cfg.Read("UI/BatchSize", &batchSizeText))
        {
            m_batchSizeField->SetValue(batchSizeText);
        }

        wxString blockSizeText;
        if (cfg.Read("SETTINGS/block_size", &blockSizeText))
        {
            m_blockSizeField->SetValue(blockSizeText);
        }

        wxString sourceLang;
        if (cfg.Read("SETTINGS/source_lang", &sourceLang))
        {
            m_sourceLangCombo->SetValue(sourceLang);
        }

        wxString targetLang;
        if (cfg.Read("SETTINGS/target_lang", &targetLang))
        {
            m_targetLangCombo->SetValue(targetLang);
        }

        // Restoring a saved path bypasses OnOutputFolderEnabledChanged() (see its comment) so
        // the value survives a restart instead of getting wiped by the "clear on enable" step
        // that's only meant for the user's own live toggle. output_folder_path is the
        // always-written persistence key (survives the checkbox being off); output_folder's
        // mere presence is still what says whether the box was checked, matching what
        // SaveSettings() writes.
        wxString outputFolderPath;
        cfg.Read("SETTINGS/output_folder_path", &outputFolderPath, "");
        m_outputFolderSavedPath = outputFolderPath;
        wxString unusedOutputFolder;
        const bool outputFolderPresent = cfg.Read("SETTINGS/output_folder", &unusedOutputFolder);
        m_outputFolderCheck->SetValue(outputFolderPresent);
        m_outputFolderField->ChangeValue(outputFolderPath.empty() ? "Put files in same folder" : outputFolderPath);
        m_outputFolderField->Enable(outputFolderPresent);
        m_outputFolderBrowseBtn->Enable(outputFolderPresent);

        // Missing key -> default prompt; an existing-but-empty one is kept empty (the user
        // deliberately cleared it), matching SRTranslate.py's own load_config() fallback.
        wxString promptText;
        cfg.Read("PROMPT/prompt", &promptText, kDefaultPrompt);
        m_promptField->ChangeValue(promptText);

        wxString retryDelayText;
        if (cfg.Read("SYSTEM/retry_delay", &retryDelayText))
        {
            m_retryDelayField->SetValue(retryDelayText);
        }

        wxString maxRetriesText;
        if (cfg.Read("SYSTEM/max_retries", &maxRetriesText))
        {
            m_maxRetriesField->SetValue(maxRetriesText);
        }

        wxString logFileText;
        if (cfg.Read("SYSTEM/logfile", &logFileText))
        {
            m_logFileField->SetValue(logFileText);
        }

        wxString logSizeText;
        if (cfg.Read("SYSTEM/logsize", &logSizeText))
        {
            m_logSizeField->SetValue(logSizeText);
        }

        cfg.Read("MODELS/gemini", &m_geminiModel, m_geminiModel);
        cfg.Read("MODELS/gpt", &m_gptModel, m_gptModel);
        cfg.Read("MODELS/claude", &m_claudeModel, m_claudeModel);
        cfg.Read("MODELS/deepl", &m_deeplModel, m_deeplModel);
        cfg.Read("MODELS/custom", &m_customModel, m_customModel);
        cfg.Read("KEYS/gemini_api", &m_geminiApi, m_geminiApi);
        cfg.Read("KEYS/gpt_api", &m_gptApi, m_gptApi);
        cfg.Read("KEYS/claude_api", &m_claudeApi, m_claudeApi);
        cfg.Read("KEYS/deepl_api", &m_deeplApi, m_deeplApi);
        cfg.Read("KEYS/custom_api", &m_customApi, m_customApi);
        cfg.Read("CUSTOM/url", &m_customUrl, m_customUrl);

        // A slot's checkbox comes back checked exactly when its ini key is present -- see the
        // comment on the SaveSettings side -- so an old ini saved before agent2/agent3 became
        // opt-in (which always had both keys) restores as both enabled, unchanged from before.
        const wxArrayString knownTranslators = AllAgentTranslatorOptions();
        wxString agent1;
        if (cfg.Read("SETTINGS/agent1", &agent1) && knownTranslators.Index(agent1) != wxNOT_FOUND)
        {
            m_currentAgentTranslator1 = agent1;
        }
        wxString agent2;
        const bool agent2Present = cfg.Read("SETTINGS/agent2", &agent2);
        if (agent2Present && knownTranslators.Index(agent2) != wxNOT_FOUND)
        {
            m_currentAgentTranslator2 = agent2;
        }
        m_agent2EnableCheck->SetValue(agent2Present);
        wxString agent3;
        const bool agent3Present = cfg.Read("SETTINGS/agent3", &agent3);
        if (agent3Present && knownTranslators.Index(agent3) != wxNOT_FOUND)
        {
            m_currentAgentTranslator3 = agent3;
        }
        m_agent3EnableCheck->SetValue(agent3Present);
        RefreshAgentAvailability();
        RefreshAllAgentFieldsFromState();
        UpdateAgentSlotVisibility();

        // One-time startup refresh of each translator's Model dropdown, for whichever key(s)
        // were already saved -- MaybeRefreshModelsFor no-ops for an empty key on its own, so
        // this is a no-op too when a translator was never configured.
        MaybeRefreshModelsFor("GEMINI", m_geminiApi);
        MaybeRefreshModelsFor("GPT", m_gptApi);
        MaybeRefreshModelsFor("CLAUDE", m_claudeApi);
        MaybeRefreshModelsFor("CUSTOM", m_customApi, m_customUrl);

        long windowW = 0;
        long windowH = 0;
        if (cfg.Read("Window/Width", &windowW) && cfg.Read("Window/Height", &windowH) &&
            windowW > 0 && windowH > 0)
        {
            SetSize(static_cast<int>(windowW), static_cast<int>(windowH));
        }

        long windowX = 0;
        long windowY = 0;
        if (cfg.Read("Window/X", &windowX) && cfg.Read("Window/Y", &windowY))
        {
            const wxPoint pos(static_cast<int>(windowX), static_cast<int>(windowY));
            // Guards against a position saved on a monitor that's since been disconnected,
            // which would otherwise place the window somewhere the user can't reach it.
            if (wxDisplay::GetFromPoint(pos) != wxNOT_FOUND)
            {
                SetPosition(pos);
            }
        }

        bool maximized = false;
        if (cfg.Read("Window/Maximized", &maximized) && maximized)
        {
            Maximize();
        }

        long settingsWidth = m_settingsOpenWidth;
        cfg.Read("Panels/SettingsWidth", &settingsWidth, static_cast<long>(m_settingsOpenWidth));
        m_settingsOpenWidth = std::clamp(static_cast<int>(settingsWidth), kSettingsMinWidth, kSettingsMaxWidth);

        long consoleHeight = m_consoleOpenHeight;
        cfg.Read("Panels/ConsoleHeight", &consoleHeight, static_cast<long>(m_consoleOpenHeight));
        m_consoleOpenHeight = std::clamp(static_cast<int>(consoleHeight), kConsoleMinHeight, kConsoleMaxHeight);
    }

    void OnSettingsToggle(wxCommandEvent &)
    {
        m_settingsOpen = !m_settingsOpen;
        m_settingsSash->SetActive(m_settingsOpen);
        if (!m_settingsOpen && m_settingsWidth == 0)
        {
            return;
        }
        // Hold the console's content at the wider of its current and final widths for the
        // whole animation: closing the drawer re-lays-out the console once right here (no gap
        // opens on its right while the viewport grows), opening it does so once on the last
        // tick (meanwhile the viewport just clips the content's right edge).
        const int viewportWidth = m_consolePanel->GetClientSize().GetWidth();
        const int targetWidth = m_settingsOpen ? m_settingsOpenWidth : 0;
        m_consoleFrozenWidth = std::max(viewportWidth, viewportWidth + m_settingsWidth - targetWidth);
        LayoutConsoleContent();
        m_settingsTimer.Start(15);
    }

    void ApplyAlternateRowsStyle(bool enabled)
    {
        long style = m_filesList->GetWindowStyleFlag();
        style = enabled ? (style | wxDV_ROW_LINES) : (style & ~wxDV_ROW_LINES);
        m_filesList->SetWindowStyleFlag(style);
        m_filesList->Refresh();
    }

    void OnAlternateRowsChanged(wxCommandEvent &)
    {
        ApplyAlternateRowsStyle(m_alternateRowsCheck->GetValue());
        SaveSettings();
    }

    void OnFilesListKeyDown(wxKeyEvent &event)
    {
        if (event.GetKeyCode() == WXK_DELETE || event.GetKeyCode() == WXK_NUMPAD_DELETE)
        {
            RemoveSelectedFiles();
            return;
        }
        if (event.ControlDown() && event.GetKeyCode() == 'A')
        {
            m_filesList->SelectAll();
            return;
        }
        event.Skip();
    }

    void RemoveSelectedFiles()
    {
        wxDataViewItemArray selected;
        m_filesList->GetSelections(selected);
        if (selected.empty())
        {
            return;
        }

        std::vector<unsigned int> rows;
        rows.reserve(selected.size());
        for (const auto &item : selected)
        {
            const int row = m_filesList->ItemToRow(item);
            if (row >= 0)
            {
                rows.push_back(static_cast<unsigned int>(row));
            }
        }

        std::sort(rows.begin(), rows.end(), std::greater<unsigned int>());
        rows.erase(std::unique(rows.begin(), rows.end()), rows.end());

        for (const auto &row : rows)
        {
            if (row < m_files.size())
            {
                m_files.erase(m_files.begin() + static_cast<std::ptrdiff_t>(row));
            }
        }

        RefreshList();
    }

    void OnFilesListBeginDrag(wxDataViewEvent &event)
    {
        const int row = m_filesList->ItemToRow(event.GetItem());
        if (row < 0)
        {
            event.Veto();
            return;
        }

        wxDataViewItemArray selected;
        m_filesList->GetSelections(selected);
        const bool rowIsSelected = std::any_of(selected.begin(), selected.end(), [&](const wxDataViewItem &item)
                                               { return m_filesList->ItemToRow(item) == row; });
        if (!rowIsSelected)
        {
            m_filesList->UnselectAll();
            m_filesList->SelectRow(static_cast<unsigned int>(row));
            selected.clear();
            selected.push_back(m_filesList->RowToItem(static_cast<unsigned int>(row)));
        }

        m_dragRows.clear();
        for (const auto &item : selected)
        {
            const int selectedRow = m_filesList->ItemToRow(item);
            if (selectedRow >= 0)
            {
                m_dragRows.push_back(static_cast<size_t>(selectedRow));
            }
        }
        std::sort(m_dragRows.begin(), m_dragRows.end());

        event.SetDataObject(new wxTextDataObject("cforms-reorder"));
        event.SetDragFlags(wxDrag_AllowMove);
        ShowDragGhost();
    }

    // Overlay windows must not intercept OLE drag hit-testing, or the cursor over them
    // reports "no drop" instead of forwarding to the list beneath. WS_EX_TRANSPARENT alone
    // isn't enough for OLE's WindowFromPoint-based hit test; combined with WS_EX_LAYERED
    // the window is excluded from that hit test entirely (the standard click-through overlay
    // recipe), so the alpha must be (re-)armed via SetLayeredWindowAttributes too.
    void MakeClickThrough(wxWindow *window)
    {
#ifdef _WIN32
        if (window == nullptr || window->GetHandle() == nullptr)
        {
            return;
        }
        HWND handle = static_cast<HWND>(window->GetHandle());
        const LONG_PTR exStyle = GetWindowLongPtr(handle, GWL_EXSTYLE);
        SetWindowLongPtr(handle, GWL_EXSTYLE, exStyle | WS_EX_TRANSPARENT | WS_EX_LAYERED);
        SetLayeredWindowAttributes(handle, 0, 255, LWA_ALPHA);
#else
        (void)window;
#endif
    }

    // Small translucent tag that follows the cursor while dragging, like Explorer's drag ghost.
    void ShowDragGhost()
    {
        if (m_dragRows.empty())
        {
            return;
        }

        const wxFileName firstFile(m_files[m_dragRows.front()].path);
        const wxString label = m_dragRows.size() == 1
                                   ? firstFile.GetFullName()
                                   : wxString::Format("%zu files", m_dragRows.size());

        if (m_dragGhostFrame == nullptr)
        {
            m_dragGhostFrame = new wxFrame(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                           wxFRAME_TOOL_WINDOW | wxFRAME_NO_TASKBAR | wxSTAY_ON_TOP | wxNO_BORDER);
            m_dragGhostFrame->SetBackgroundColour(GetAccentColor());
            auto *sizer = new wxBoxSizer(wxHORIZONTAL);
            m_dragGhostIcon = new wxStaticBitmap(m_dragGhostFrame, wxID_ANY, wxNullBitmap);
            m_dragGhostLabel = new wxStaticText(m_dragGhostFrame, wxID_ANY, wxEmptyString);
            m_dragGhostLabel->SetForegroundColour(*wxWHITE);
            sizer->Add(m_dragGhostIcon, 0, wxALL | wxALIGN_CENTER_VERTICAL, 6);
            sizer->Add(m_dragGhostLabel, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, 8);
            m_dragGhostFrame->SetSizer(sizer);
            MakeClickThrough(m_dragGhostFrame);
        }

        m_dragGhostIcon->SetBitmap(wxBitmap(GetFileIcon(firstFile)));
        m_dragGhostLabel->SetLabel(label);
        m_dragGhostFrame->GetSizer()->Fit(m_dragGhostFrame);
        m_dragGhostFrame->SetTransparent(210);
        MoveDragGhost(wxGetMousePosition());
        m_dragGhostFrame->Show();
    }

    void MoveDragGhost(const wxPoint &screenPos)
    {
        if (m_dragGhostFrame != nullptr)
        {
            m_dragGhostFrame->Move(screenPos.x + 18, screenPos.y + 18);
        }
    }

    // Thin accent-colored bar between rows showing where the dragged files will land.
    void ShowInsertionLine()
    {
        if (m_dropTargetRow < 0 || static_cast<size_t>(m_dropTargetRow) >= m_files.size())
        {
            HideReorderIndicator();
            return;
        }

        const wxDataViewItem item = m_filesList->RowToItem(static_cast<unsigned int>(m_dropTargetRow));
        const wxRect rect = m_filesList->GetItemRect(item);
        if (rect.GetWidth() <= 0)
        {
            HideReorderIndicator();
            return;
        }

        const int lineY = m_dropBefore ? rect.GetTop() : rect.GetBottom();
        const wxPoint screenPos = m_filesList->ClientToScreen(wxPoint(rect.GetLeft(), lineY));

        if (m_dropIndicatorFrame == nullptr)
        {
            m_dropIndicatorFrame = new wxFrame(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize,
                                               wxFRAME_TOOL_WINDOW | wxFRAME_NO_TASKBAR | wxSTAY_ON_TOP | wxNO_BORDER);
            m_dropIndicatorFrame->SetBackgroundColour(GetAccentColor());
            MakeClickThrough(m_dropIndicatorFrame);
        }
        m_dropIndicatorFrame->SetSize(screenPos.x, screenPos.y - 1, rect.GetWidth(), 3);
        m_dropIndicatorFrame->Show();
    }

    void EndReorderDrag()
    {
        m_dragRows.clear();
        m_dropTargetRow = -1;
        HideReorderIndicator();
        if (m_dragGhostFrame != nullptr)
        {
            m_dragGhostFrame->Hide();
        }
    }

    // Safety net: if an OLE drag is cancelled outside any valid drop target, the DROP event
    // never fires, so clear any leftover ghost/indicator on the next mouse-up we do see.
    void OnFrameLeftUpSafety(wxMouseEvent &event)
    {
        event.Skip();
        if (IsReorderingFiles())
        {
            EndReorderDrag();
        }
    }

    void OnButtonStyleChanged(wxCommandEvent &)
    {
        m_roundCorners = m_roundCornersCheck->GetValue();
        ApplyButtonStyle();
        SaveSettings();
    }

    // Returns the per-translator model/API state slot for "GEMINI"/"GPT"/"CLAUDE"/"DEEPL"/"GOOGLE"/"CUSTOM"
    // -- used to save/restore the Model and API fields as a slot's translator selection changes,
    // so each translator keeps its own values even though only one is shown at a time.
    wxString &ModelStateFor(const wxString &translator)
    {
        if (translator == "GPT")
        {
            return m_gptModel;
        }
        if (translator == "CLAUDE")
        {
            return m_claudeModel;
        }
        if (translator == "DEEPL")
        {
            return m_deeplModel;
        }
        if (translator == "GOOGLE")
        {
            return m_googleModel;
        }
        if (translator == "CUSTOM")
        {
            return m_customModel;
        }
        return m_geminiModel;
    }

    wxString &ApiStateFor(const wxString &translator)
    {
        if (translator == "GPT")
        {
            return m_gptApi;
        }
        if (translator == "CLAUDE")
        {
            return m_claudeApi;
        }
        if (translator == "DEEPL")
        {
            return m_deeplApi;
        }
        if (translator == "GOOGLE")
        {
            return m_googleApi;
        }
        if (translator == "CUSTOM")
        {
            return m_customApi;
        }
        return m_geminiApi;
    }

    // Only CUSTOM has a URL to remember (see TranslatorNeedsUrl()) -- every other translator's
    // endpoint is fixed, so this just routes everything else to a shared, never-shown dummy so
    // callers (SyncAgentFieldsToState/RefreshAgentFieldsFromState) don't need their own CUSTOM
    // special-casing on top of TranslatorNeedsUrl()'s visibility check.
    wxString &UrlStateFor(const wxString &translator)
    {
        if (translator == "CUSTOM")
        {
            return m_customUrl;
        }
        static wxString unused;
        return unused;
    }

    // Preset endpoint URLs offered in the CUSTOM agent's URL combo (see BuildUi()) -- picked
    // from the dropdown, or any other OpenAI-compatible endpoint typed by hand instead, since
    // the combo is editable. aitunnel.ru is listed first since it's also m_customUrl's default.
    static wxArrayString CustomUrlPresetOptions()
    {
        wxArrayString options;
        options.Add("https://api.aitunnel.ru/v1");
        options.Add("https://openrouter.ai/api/v1");
        options.Add("https://api.airouter.io/v1");
        return options;
    }

    // Where to get an API key for each translator -- shown as the "API" field's own label,
    // turned into a clickable link (see BuildUi()/RefreshAgentFieldsFromState()) so the user
    // doesn't have to go hunting for the right console/dashboard themselves.
    static wxString ApiKeyUrlForTranslator(const wxString &translator)
    {
        if (translator == "GPT")
        {
            return "https://platform.openai.com/api-keys";
        }
        if (translator == "CLAUDE")
        {
            return "https://console.anthropic.com/settings/keys";
        }
        if (translator == "DEEPL")
        {
            return "https://www.deepl.com/en/your-account/keys";
        }
        if (translator == "GOOGLE")
        {
            // Never actually shown -- GOOGLE's API row is always hidden (see
            // TranslatorNeedsApiKey()) since the free Google Translate needs no key at all.
            return wxString();
        }
        if (translator == "CUSTOM")
        {
            // Points at aitunnel.ru (the default endpoint -- see m_customUrl) since that's the
            // one aggregator this app can name in advance; a user pointing URL at a different
            // aggregator (e.g. airouter.io) gets their key from that service's own dashboard
            // instead.
            return "https://aitunnel.ru/";
        }
        return "https://aistudio.google.com/api-keys";
    }

    // GOOGLE (free Google Translate) needs no API key; DEEPL and GOOGLE both have no concept
    // of a model to pick -- see UpdateAgentSlotVisibility(), which hides each slot's API/Model
    // rows accordingly no matter which of the three slots currently shows that translator.
    static bool TranslatorNeedsApiKey(const wxString &translator)
    {
        return translator != "GOOGLE";
    }

    static bool TranslatorNeedsModel(const wxString &translator)
    {
        return translator != "GOOGLE" && translator != "DEEPL";
    }

    // Only CUSTOM (a user-supplied OpenAI-compatible aggregator) needs an endpoint URL --
    // every other translator's endpoint is hardcoded in its own *Translate.py.
    static bool TranslatorNeedsUrl(const wxString &translator)
    {
        return translator == "CUSTOM";
    }

    // GEMINI/GPT/CLAUDE/CUSTOM each have a list_*_models.exe (see
    // py_scripts/SRTranslate/list_google_models.py, list_openai_models.py,
    // list_anthropic_models.py, list_custom_models.py); DEEPL has none, hence the nullptr returns below in both lookups.
    wxArrayString *ModelOptionsForIfSupported(const wxString &translator)
    {
        if (translator == "GEMINI")
        {
            return &m_geminiModelOptions;
        }
        if (translator == "GPT")
        {
            return &m_gptModelOptions;
        }
        if (translator == "CLAUDE")
        {
            return &m_claudeModelOptions;
        }
        if (translator == "CUSTOM")
        {
            return &m_customModelOptions;
        }
        return nullptr;
    }

    wxString *LastFetchedKeyFor(const wxString &translator)
    {
        if (translator == "GEMINI")
        {
            return &m_geminiApiKeyFetched;
        }
        if (translator == "GPT")
        {
            return &m_gptApiKeyFetched;
        }
        if (translator == "CLAUDE")
        {
            return &m_claudeApiKeyFetched;
        }
        if (translator == "CUSTOM")
        {
            return &m_customApiKeyFetched;
        }
        return nullptr;
    }

    static wxString ModelListScriptIdFor(const wxString &translator)
    {
        if (translator == "GPT")
        {
            return "Python/list_openai_models";
        }
        if (translator == "CLAUDE")
        {
            return "Python/list_anthropic_models";
        }
        if (translator == "CUSTOM")
        {
            return "Python/list_custom_models";
        }
        return "Python/list_google_models";
    }

    // Repopulates one agent slot's Model combo from a translator's cached fetched list (if any
    // exists yet -- see OnModelListFetched), preserving the slot's current selection when it's
    // still among the fetched options and otherwise falling back to the persisted model string.
    // No-op if this slot isn't the one currently showing that translator.
    void ApplyModelOptionsToSlot(AccentComboBox *modelCombo, wxString &currentTranslator, const wxString &translator)
    {
        if (modelCombo == nullptr || currentTranslator != translator)
        {
            return;
        }
        const wxArrayString *options = ModelOptionsForIfSupported(translator);
        if (options == nullptr || options->IsEmpty())
        {
            return;
        }
        const wxString previousSelection = modelCombo->GetValue();
        modelCombo->Clear();
        for (const auto &option : *options)
        {
            modelCombo->Append(option);
        }
        int index = options->Index(previousSelection);
        if (index == wxNOT_FOUND)
        {
            index = options->Index(ModelStateFor(translator));
        }
        modelCombo->SetSelection(index == wxNOT_FOUND ? 0 : index);
        ModelStateFor(translator) = modelCombo->GetValue();
    }

    void ApplyModelOptionsToMatchingSlot(const wxString &translator)
    {
        ApplyModelOptionsToSlot(m_model1Combo, m_currentAgentTranslator1, translator);
        ApplyModelOptionsToSlot(m_model2Combo, m_currentAgentTranslator2, translator);
        ApplyModelOptionsToSlot(m_model3Combo, m_currentAgentTranslator3, translator);
    }

    // Launches list_google_models.exe/list_openai_models.exe/list_custom_models.exe for one
    // translator's current API key. Mirrors resolve_api_keys() in SRTranslate.py: if the
    // field's value is an existing file (resolved relative to the exe's own directory, same as
    // BrowseApiKeyFileInto stores it -- not the process's own cwd, which isn't guaranteed to
    // match), it's passed as --keys-file; otherwise it's treated as a literal key and passed
    // via the same environment variable the script itself checks first
    // (GOOGLE_API_KEY/OPENAI_API_KEY/ANTHROPIC_API_KEY/CUSTOM_API_KEY), set only for the instant of the
    // wxExecute() call that spawns the child, then restored. urlValue is CUSTOM-only (ignored,
    // and left out of the env entirely, for every other translator) -- see list_custom_models.py.
    void StartModelListFetch(const wxString &translator, const wxString &apiValue, const wxString &urlValue = wxString())
    {
        const ScriptEntry *script = FindScriptById(ModelListScriptIdFor(translator));
        if (script == nullptr || !wxFileExists(script->path))
        {
            // Dev-mode build (nothing packaged yet) or a stray missing exe -- fail silently,
            // same as any other purely best-effort background refresh.
            return;
        }

        wxString commandBase = QuoteArgument(script->path);

        wxFileName candidate(apiValue);
        if (!candidate.IsAbsolute())
        {
            candidate.MakeAbsolute(wxFileName(ResolveIniPath()).GetPath());
        }

        const wxString envVarName = translator == "GPT" ? "OPENAI_API_KEY"
                                     : translator == "CLAUDE" ? "ANTHROPIC_API_KEY"
                                     : translator == "CUSTOM" ? "CUSTOM_API_KEY"
                                                               : "GOOGLE_API_KEY";
        wxString previousEnvValue;
        const bool hadPreviousEnv = wxGetEnv(envVarName, &previousEnvValue);
        const bool isKeyFile = candidate.FileExists();
        if (isKeyFile)
        {
            commandBase += " --keys-file " + QuoteArgument(candidate.GetFullPath());
        }
        else
        {
            wxSetEnv(envVarName, apiValue);
        }

        const bool isCustom = translator == "CUSTOM";
        wxString previousUrlEnvValue;
        bool hadPreviousUrlEnv = false;
        if (isCustom)
        {
            hadPreviousUrlEnv = wxGetEnv("CUSTOM_API_URL", &previousUrlEnvValue);
            wxSetEnv("CUSTOM_API_URL", urlValue);
        }

        auto *process = new ModelListProcess(this, translator, apiValue);
        if (wxExecute(commandBase, wxEXEC_ASYNC | wxEXEC_HIDE_CONSOLE, process) == 0)
        {
            delete process;
        }
        else
        {
            // See the class comment on ModelListProcess: without this, a long enough model
            // listing fills the pipe buffer and blocks the child forever, so OnTerminate (and
            // thus the whole Model dropdown refresh) would never fire.
            m_activeModelListFetches.push_back(process);
            if (!m_modelFetchPollTimer.IsRunning())
            {
                m_modelFetchPollTimer.Start(150);
            }
        }

        if (!isKeyFile)
        {
            if (hadPreviousEnv)
            {
                wxSetEnv(envVarName, previousEnvValue);
            }
            else
            {
                wxUnsetEnv(envVarName);
            }
        }
        if (isCustom)
        {
            if (hadPreviousUrlEnv)
            {
                wxSetEnv("CUSTOM_API_URL", previousUrlEnvValue);
            }
            else
            {
                wxUnsetEnv("CUSTOM_API_URL");
            }
        }
    }

    // Triggers a model-list refresh for one translator's API key -- called once at startup for
    // whichever key(s) are already saved, and every time an agent slot's API (or, for CUSTOM,
    // URL) field commits an edit (kill focus) or loads a keys file (browse button). No-op for
    // an empty key (nothing to look up), for DEEPL (no listing script exists for it), or when
    // neither the key nor (for CUSTOM) the URL changed since whatever they were last fetched
    // (or requested) for -- so switching an agent slot's translator back and forth, which
    // re-displays the same persisted key/URL, never refires it. urlValue is ignored for every
    // translator except CUSTOM, whose model list depends on the endpoint too.
    void MaybeRefreshModelsFor(const wxString &translator, const wxString &apiFieldValue, const wxString &urlFieldValue = wxString())
    {
        wxString *lastKey = LastFetchedKeyFor(translator);
        if (lastKey == nullptr)
        {
            return;
        }
        wxString trimmed = apiFieldValue;
        trimmed.Trim(true).Trim(false);
        if (trimmed.IsEmpty())
        {
            *lastKey = wxString();
            m_customUrlFetched = wxString();
            return;
        }

        wxString trimmedUrl = urlFieldValue;
        trimmedUrl.Trim(true).Trim(false);
        const bool isCustom = translator == "CUSTOM";
        if (trimmed == *lastKey && (!isCustom || trimmedUrl == m_customUrlFetched))
        {
            return;
        }
        *lastKey = trimmed;
        if (isCustom)
        {
            m_customUrlFetched = trimmedUrl;
        }
        StartModelListFetch(translator, trimmed, trimmedUrl);
    }

    // Pushes one agent slot's currently-displayed URL/Model/API values back into the
    // per-translator state for whichever translator was selected before this call -- called
    // right before switching that slot's selection, and before saving to the ini.
    void SyncAgentFieldsToState(wxString &currentTranslator, AccentComboBox *modelCombo, AccentTextCtrl *apiField,
                                 AccentComboBox *urlField = nullptr)
    {
        if (modelCombo == nullptr || apiField == nullptr)
        {
            return;
        }
        ModelStateFor(currentTranslator) = modelCombo->GetValue();
        ApiStateFor(currentTranslator) = apiField->GetValue();
        if (urlField != nullptr)
        {
            UrlStateFor(currentTranslator) = urlField->GetValue();
        }
    }

    void SyncAllAgentFieldsToState()
    {
        SyncAgentFieldsToState(m_currentAgentTranslator1, m_model1Combo, m_apiField1, m_urlField1);
        SyncAgentFieldsToState(m_currentAgentTranslator2, m_model2Combo, m_apiField2, m_urlField2);
        SyncAgentFieldsToState(m_currentAgentTranslator3, m_model3Combo, m_apiField3, m_urlField3);
    }

    // Repopulates one agent slot's Model combo, API field, URL field, and API-key link from
    // per-translator state, for whichever translator that slot now shows. The Model combo shows
    // the full fetched list for that translator if one's been cached already (see
    // OnModelListFetched), selecting the persisted model string within it when present;
    // otherwise it just shows that one persisted string, same as before model lists existed.
    void RefreshAgentFieldsFromState(wxString &currentTranslator, AccentComboBox *modelCombo, AccentTextCtrl *apiField,
                                      wxHyperlinkCtrl *apiLink = nullptr, AccentComboBox *urlField = nullptr)
    {
        if (modelCombo == nullptr || apiField == nullptr)
        {
            return;
        }
        modelCombo->Clear();
        const wxArrayString *cachedOptions = ModelOptionsForIfSupported(currentTranslator);
        if (cachedOptions != nullptr && !cachedOptions->IsEmpty())
        {
            for (const auto &option : *cachedOptions)
            {
                modelCombo->Append(option);
            }
            const int index = cachedOptions->Index(ModelStateFor(currentTranslator));
            modelCombo->SetSelection(index == wxNOT_FOUND ? 0 : index);
        }
        else
        {
            modelCombo->Append(ModelStateFor(currentTranslator));
            modelCombo->SetSelection(0);
        }
        apiField->ChangeValue(ApiStateFor(currentTranslator));
        if (apiLink != nullptr)
        {
            apiLink->SetURL(ApiKeyUrlForTranslator(currentTranslator));
        }
        if (urlField != nullptr)
        {
            // AccentComboBox::SetValue routes through wxTextCtrl::ChangeValue internally in
            // editable mode (no separate ChangeValue of its own), so this doesn't spuriously
            // fire wxEVT_TEXT -- same "silent" semantics as AccentTextCtrl::ChangeValue.
            urlField->SetValue(UrlStateFor(currentTranslator));
        }
    }

    void RefreshAllAgentFieldsFromState()
    {
        RefreshAgentFieldsFromState(m_currentAgentTranslator1, m_model1Combo, m_apiField1, m_apiLink1, m_urlField1);
        RefreshAgentFieldsFromState(m_currentAgentTranslator2, m_model2Combo, m_apiField2, m_apiLink2, m_urlField2);
        RefreshAgentFieldsFromState(m_currentAgentTranslator3, m_model3Combo, m_apiField3, m_apiLink3, m_urlField3);
    }

    void OnAgent1Changed(wxCommandEvent &)
    {
        SyncAgentFieldsToState(m_currentAgentTranslator1, m_model1Combo, m_apiField1, m_urlField1);
        m_currentAgentTranslator1 = m_agent1Combo->GetValue();
        RefreshAgentFieldsFromState(m_currentAgentTranslator1, m_model1Combo, m_apiField1, m_apiLink1, m_urlField1);
        // Agent1's new pick may now collide with whatever agent2/3 already had selected.
        RefreshAgentAvailability();
        SaveSettings();
    }

    void OnAgent2Changed(wxCommandEvent &)
    {
        SyncAgentFieldsToState(m_currentAgentTranslator2, m_model2Combo, m_apiField2, m_urlField2);
        m_currentAgentTranslator2 = m_agent2Combo->GetValue();
        RefreshAgentFieldsFromState(m_currentAgentTranslator2, m_model2Combo, m_apiField2, m_apiLink2, m_urlField2);
        // Agent2's new pick may now collide with whatever agent3 already had selected.
        RefreshAgentAvailability();
        SaveSettings();
    }

    void OnAgent3Changed(wxCommandEvent &)
    {
        SyncAgentFieldsToState(m_currentAgentTranslator3, m_model3Combo, m_apiField3, m_urlField3);
        m_currentAgentTranslator3 = m_agent3Combo->GetValue();
        RefreshAgentFieldsFromState(m_currentAgentTranslator3, m_model3Combo, m_apiField3, m_apiLink3, m_urlField3);
        // Nothing depends on agent3's pick (it's the last slot), but its own API/Model rows
        // still need to react to its new translator -- see UpdateAgentSlotVisibility().
        UpdateAgentSlotVisibility();
        SaveSettings();
    }

    // Bound directly to every settings-panel/toolbar control that needs nothing but "persist
    // now" on change (mode, source/target language, the three Model combos) -- see BuildUi().
    void OnAnySettingChanged(wxCommandEvent &)
    {
        SaveSettings();
    }

    wxArrayString AllAgentTranslatorOptions() const
    {
        wxArrayString options;
        options.Add("GEMINI");
        options.Add("GPT");
        options.Add("CLAUDE");
        options.Add("DEEPL");
        options.Add("GOOGLE");
        options.Add("CUSTOM");
        return options;
    }

    static void RemoveTranslatorIfPresent(wxArrayString &options, const wxString &translator)
    {
        const int index = options.Index(translator);
        if (index != wxNOT_FOUND)
        {
            options.RemoveAt(static_cast<size_t>(index));
        }
    }

    // Rebuilds one agent slot's dropdown to the given (already-filtered) options. If the
    // slot's currently-selected translator got excluded -- claimed by an earlier slot since
    // this slot last picked it -- falls back to the first still-available translator and
    // carries over the URL/Model/API state the same way a manual selection change would.
    void ApplyAgentComboOptions(AccentComboBox *combo, wxString &currentTranslator, AccentComboBox *modelCombo,
                                 AccentTextCtrl *apiField, wxHyperlinkCtrl *apiLink, const wxArrayString &options,
                                 AccentComboBox *urlField = nullptr)
    {
        if (!options.IsEmpty() && options.Index(currentTranslator) == wxNOT_FOUND)
        {
            SyncAgentFieldsToState(currentTranslator, modelCombo, apiField, urlField);
            currentTranslator = options[0];
            RefreshAgentFieldsFromState(currentTranslator, modelCombo, apiField, apiLink, urlField);
        }
        combo->Clear();
        for (const auto &option : options)
        {
            combo->Append(option);
        }
        combo->SetValue(currentTranslator);
    }

    // Excludes each earlier agent slot's chosen translator from the next slot's dropdown (see
    // OnAgent1/2Changed above).
    void RefreshAgentAvailability()
    {
        const wxArrayString allTranslators = AllAgentTranslatorOptions();
        ApplyAgentComboOptions(m_agent1Combo, m_currentAgentTranslator1, m_model1Combo, m_apiField1, m_apiLink1, allTranslators, m_urlField1);

        wxArrayString options2 = allTranslators;
        RemoveTranslatorIfPresent(options2, m_currentAgentTranslator1);
        ApplyAgentComboOptions(m_agent2Combo, m_currentAgentTranslator2, m_model2Combo, m_apiField2, m_apiLink2, options2, m_urlField2);

        wxArrayString options3 = options2;
        RemoveTranslatorIfPresent(options3, m_currentAgentTranslator2);
        ApplyAgentComboOptions(m_agent3Combo, m_currentAgentTranslator3, m_model3Combo, m_apiField3, m_apiLink3, options3, m_urlField3);

        // A forced reassignment above (or just a manual pick) may have changed which
        // translator any slot shows, which in turn can change which of its rows should be
        // visible -- see UpdateAgentSlotVisibility().
        UpdateAgentSlotVisibility();
    }

    // Each slot's URL/API/Model rows are hidden for whichever translator doesn't need them
    // (GOOGLE needs neither API nor Model, DEEPL needs no Model, only CUSTOM needs URL -- see
    // TranslatorNeedsApiKey()/TranslatorNeedsModel()/TranslatorNeedsUrl()), on top of the
    // 2nd/3rd slots' own opt-in checkbox: unchecking a slot's checkbox hides its rows entirely
    // regardless of translator, and unchecking agent2 also hides agent3's whole block -- there
    // is no point offering a 3rd fallback translator while there's no 2nd one.
    void UpdateAgentSlotVisibility()
    {
        // recursive=true so the actual controls inside a hidden block (not just its layout
        // slot) stop being shown -- otherwise a zero-size-but-still-"shown" wxTextCtrl could
        // still pick up focus via Tab.
        m_agent1SlotContainer->Show(m_agent1UrlBlock, TranslatorNeedsUrl(m_currentAgentTranslator1), true);
        m_agent1SlotContainer->Show(m_agent1ApiBlock, TranslatorNeedsApiKey(m_currentAgentTranslator1), true);
        m_agent1SlotContainer->Show(m_agent1ModelBlock, TranslatorNeedsModel(m_currentAgentTranslator1), true);

        const bool agent2Enabled = m_agent2EnableCheck->GetValue();
        m_agent2Combo->Enable(agent2Enabled);
        m_agent2SlotContainer->Show(m_agent2UrlBlock, agent2Enabled && TranslatorNeedsUrl(m_currentAgentTranslator2), true);
        m_agent2SlotContainer->Show(m_agent2ApiBlock, agent2Enabled && TranslatorNeedsApiKey(m_currentAgentTranslator2), true);
        m_agent2SlotContainer->Show(m_agent2ModelBlock, agent2Enabled && TranslatorNeedsModel(m_currentAgentTranslator2), true);

        m_settingsPanel->GetSizer()->Show(m_agent3SlotContainer, agent2Enabled, true);
        const bool agent3Enabled = agent2Enabled && m_agent3EnableCheck->GetValue();
        m_agent3Combo->Enable(agent3Enabled);
        m_agent3SlotContainer->Show(m_agent3UrlBlock, agent3Enabled && TranslatorNeedsUrl(m_currentAgentTranslator3), true);
        m_agent3SlotContainer->Show(m_agent3ApiBlock, agent3Enabled && TranslatorNeedsApiKey(m_currentAgentTranslator3), true);
        m_agent3SlotContainer->Show(m_agent3ModelBlock, agent3Enabled && TranslatorNeedsModel(m_currentAgentTranslator3), true);

        m_settingsPanel->Layout();
    }

    void OnAgentEnabledChanged(wxCommandEvent &)
    {
        UpdateAgentSlotVisibility();
        SaveSettings();
    }

    // Checking the box restores whatever path was last remembered (empty if the user never
    // set one, left ready for a typed or browsed path); unchecking it remembers the field's
    // current real value in m_outputFolderSavedPath first, then shows it greyed-out (or the
    // placeholder, if there was never a real value) so the path stays visible but inert. A
    // path restored from settings.ini on startup goes through LoadSettings() instead, which
    // seeds m_outputFolderSavedPath the same way before calling this indirectly-equivalent
    // display logic, so an existing value isn't wiped out just by the app re-applying it on
    // launch.
    void OnOutputFolderEnabledChanged(wxCommandEvent &)
    {
        const bool enabled = m_outputFolderCheck->GetValue();
        if (enabled)
        {
            m_outputFolderField->ChangeValue(m_outputFolderSavedPath);
        }
        else
        {
            m_outputFolderSavedPath = m_outputFolderField->GetValue();
            m_outputFolderField->ChangeValue(m_outputFolderSavedPath.empty() ? "Put files in same folder" : m_outputFolderSavedPath);
        }
        m_outputFolderField->Enable(enabled);
        m_outputFolderBrowseBtn->Enable(enabled);
        SaveSettings();
    }

    // Lets the user point at a text file of API keys instead of typing a key directly; the
    // chosen path is stored relative to this exe's own directory (where settings.ini lives)
    // when possible, since that's the working directory the launched script sees too, and
    // falls back to an absolute path when the file lives on a different drive OR anywhere
    // outside that directory tree (a ".." relative path). The portable build only ever ships
    // its own <name>_build\ folder -- anything reached by climbing out of it (e.g. a file
    // sitting elsewhere under the C_FORMS repo during development) won't exist at all once the
    // build is copied to another machine, so such a path has to be stored absolute instead.
    void BrowseApiKeyFileInto(AccentTextCtrl *targetField)
    {
        wxFileDialog dialog(this, "Select API keys file", "", "", "Text files (*.txt)|*.txt|All files (*.*)|*.*",
                            wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dialog.ShowModal() == wxID_CANCEL)
        {
            return;
        }

        wxFileName picked(dialog.GetPath());
        const wxString exeDir = wxFileName(ResolveIniPath()).GetPath();
        wxString pathToStore = picked.GetFullPath();
        if (picked.MakeRelativeTo(exeDir))
        {
            const wxString relativePath = picked.GetFullPath(wxPATH_NATIVE);
            if (!relativePath.StartsWith(".."))
            {
                pathToStore = relativePath;
            }
        }
        targetField->ChangeValue(pathToStore);
    }

    // Same relative-vs-absolute logic as BrowseApiKeyFileInto() above, just for a folder
    // instead of a file -- see its comment for why relative is preferred but not forced.
    void BrowseOutputFolderInto(AccentTextCtrl *targetField)
    {
        wxDirDialog dialog(this, "Select output folder", targetField->GetValue(),
                           wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
        if (dialog.ShowModal() == wxID_CANCEL)
        {
            return;
        }

        wxFileName picked = wxFileName::DirName(dialog.GetPath());
        const wxString exeDir = wxFileName(ResolveIniPath()).GetPath();
        wxString pathToStore = picked.GetFullPath();
        if (picked.MakeRelativeTo(exeDir))
        {
            const wxString relativePath = picked.GetFullPath(wxPATH_NATIVE);
            if (!relativePath.StartsWith(".."))
            {
                pathToStore = relativePath;
            }
        }
        targetField->ChangeValue(pathToStore);
    }

    // Parses the settings-panel batch-size field for "Parallel" mode's concurrency limit;
    // falls back to the default of 10 for empty/non-numeric/non-positive input rather than
    // rejecting it outright, since this is a convenience field, not validated user input.
    int GetBatchSize() const
    {
        long value = 10;
        if (m_batchSizeField == nullptr || !m_batchSizeField->GetValue().ToLong(&value) || value < 1)
        {
            value = 10;
        }
        return static_cast<int>(value);
    }

    void OnRunScript(wxCommandEvent &)
    {
        const ScriptEntry *script = FindActiveScript();
        if (script == nullptr)
        {
            wxMessageBox("SRTranslate script not found.", "Run Script", wxOK | wxICON_INFORMATION, this);
            return;
        }
        if (m_files.empty())
        {
            wxMessageBox("Add one or more files first.", "Run Script", wxOK | wxICON_INFORMATION, this);
            return;
        }
        if (m_batchRunning)
        {
            wxMessageBox("A run is already in progress.", "Run Script", wxOK | wxICON_INFORMATION, this);
            return;
        }

        wxString commandBase;
        if (!ResolveScriptCommandBase(*script, commandBase))
        {
            return;
        }

        // Files already marked Complete from an earlier run are left untouched and excluded
        // from this run's queue -- so hitting Run again after some files failed (or just to
        // pick up newly-added ones) retries everything that isn't Complete without the user
        // having to clear the whole list first. Failure/In queue/In progress (the latter a
        // stale leftover from e.g. a previous Stop) are all reset and requeued as before.
        m_pendingFileIndices.clear();
        for (size_t i = 0; i < m_files.size(); ++i)
        {
            if (m_files[i].status == "Complete")
            {
                continue;
            }
            m_files[i].status = "In queue";
            m_files[i].progress = 0.0;
            m_pendingFileIndices.push_back(i);
        }

        if (m_pendingFileIndices.empty())
        {
            wxMessageBox("Every file is already marked Complete. Remove them from the list to run again.",
                         "Run Script", wxOK | wxICON_INFORMATION, this);
            return;
        }

        m_progressBar->SetActive(true);

        // Sequential (1 at a time) or Parallel (up to the configured batch size at a time)
        const int modeSelection = m_modeCombo->GetSelection();
        m_runCommandBase = commandBase;
        m_maxConcurrentRuns = modeSelection == 0 ? 1 : GetBatchSize();
        m_activeRunCount = 0;
        m_batchRunning = true;
        // Reflects any already-Complete files immediately instead of a misleading hard reset
        // to 0% -- see the comment on UpdateRunProgress().
        UpdateRunProgress();
        FillRunSlots();

        RefreshList();
    }

    // Resolves the packaged exe (Python scripts) or a shell invocation for a script,
    // without any file arguments yet. Shows its own error dialog and returns false on failure.
    bool ResolveScriptCommandBase(const ScriptEntry &script, wxString &commandBase)
    {
        if (script.id.StartsWith("Python/"))
        {
            // script.path already points straight at the built py_scripts\<name>.exe --
            // DiscoverPythonScripts finds it there directly, there's no separate source
            // file or apps\ subfolder to resolve a name against anymore.
            if (!wxFileExists(script.path))
            {
                wxMessageBox("Packaged application not found. Run build.cmd first.\n\n" + script.path,
                             "Run Script",
                             wxOK | wxICON_WARNING,
                             this);
                return false;
            }
            commandBase = QuoteArgument(script.path);
        }
        else if (script.id.StartsWith("PowerShell/"))
        {
            if (!PreparePowerShellDependencies(script))
            {
                return false;
            }
            commandBase = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File " + QuoteArgument(script.path);
        }
        else
        {
            // CALL makes cmd.exe wait for the batch file and preserves every quoted file argument.
            commandBase = "cmd.exe /d /c call " + QuoteArgument(script.path);
        }
        return true;
    }

    // Launches queued files up to m_maxConcurrentRuns at a time (1 = sequential, 10 = parallel);
    // called again from OnScriptProcessFinished whenever a slot frees up.
    void FillRunSlots()
    {
        while (m_activeRunCount < m_maxConcurrentRuns && !m_pendingFileIndices.empty())
        {
            const size_t fileIndex = m_pendingFileIndices.front();
            m_pendingFileIndices.pop_front();
            StartFileRun(fileIndex);
        }

        if (m_activeRunCount == 0 && m_pendingFileIndices.empty())
        {
            m_batchRunning = false;
        }
    }

    // Averages every file's own progress (0 while queued, 0..1 while running and reporting,
    // 1 once finished either way) across the whole batch and pushes it to the toolbar
    // progress bar.
    void UpdateRunProgress()
    {
        if (m_files.empty())
        {
            m_progressBar->SetProgress(0.0);
            return;
        }
        double sum = 0.0;
        for (const auto &file : m_files)
        {
            sum += file.progress;
        }
        m_progressBar->SetProgress(sum / static_cast<double>(m_files.size()));
    }

    void StartFileRun(size_t fileIndex)
    {
        if (fileIndex >= m_files.size())
        {
            return;
        }

        m_files[fileIndex].status = "In progress";
        RefreshList();

        const wxString label = wxFileName(m_files[fileIndex].path).GetFullName();
        const wxString command = m_runCommandBase + " " + QuoteArgument(m_files[fileIndex].path);
        auto *process = new ScriptProcess(this, fileIndex, label);
        const long pid = wxExecute(command, wxEXEC_ASYNC | wxEXEC_HIDE_CONSOLE, process);
        if (pid == 0)
        {
            delete process;
            m_files[fileIndex].status = "Failure";
            m_files[fileIndex].progress = 1.0;
            AppendConsoleLine(label, "Unable to start the script.", true);
            UpdateRunProgress();
            RefreshList();
            FillRunSlots();
            return;
        }

        process->SetPid(pid);
        StartConsolePolling(process);
        ++m_activeRunCount;
    }

    // Instantly kills every currently-running script instance and drops whatever's still
    // queued, rather than just letting the next pending file take over the freed slot the
    // way a normal finish would (see OnScriptProcessFinished/FillRunSlots) -- Stop means
    // "halt the whole run right now", not "skip to the next file". The command wrapper
    // launched here (cmd.exe /c call ..., powershell.exe -File ...) is only ever the direct
    // child wxExecute gave us the pid for; the actual script interpreter/exe runs one level
    // further down as its child, so a plain wxProcess::Kill on that one pid would leave the
    // real work orphaned and still running. taskkill /T walks the whole process tree instead.
    void OnStopScript(wxCommandEvent &)
    {
        if (m_activeProcesses.empty())
        {
            return;
        }

        m_pendingFileIndices.clear();

        // Snapshot the pids before killing anything: wxExecute(..., wxEXEC_SYNC) below pumps
        // the event loop while it waits for each taskkill to finish, which lets wx notice an
        // already-killed process exit and call OnScriptProcessFinished() reentrantly -- that
        // erases from m_activeProcesses, and mutating the same vector this loop is iterating
        // is exactly what was making a handful of processes get skipped each time.
        std::vector<long> pids;
        pids.reserve(m_activeProcesses.size());
        for (ScriptProcess *process : m_activeProcesses)
        {
            pids.push_back(process->GetPid());
        }

        for (long pid : pids)
        {
            if (pid > 0)
            {
                wxExecute(wxString::Format("taskkill /PID %ld /T /F", pid), wxEXEC_SYNC | wxEXEC_HIDE_CONSOLE);
            }
        }
    }

    // Registers a just-launched process so OnConsolePollTimer drains its output, starting
    // the poll timer if this is the first process currently running.
    void StartConsolePolling(ScriptProcess *process)
    {
        m_activeProcesses.push_back(process);
        if (!m_consolePollTimer.IsRunning())
        {
            m_consolePollTimer.Start(150);
        }
    }

    void OnClose(wxCloseEvent &evt)
    {
        SaveSettings();
        evt.Skip();
    }
};

bool FilesDropTarget::OnDropFiles(wxCoord, wxCoord, const wxArrayString &filenames)
{
    if (m_frame == nullptr)
    {
        return false;
    }

    m_frame->AddFiles(filenames);
    return true;
}

ListDropTarget::ListDropTarget(MainFrame *frame) : m_frame(frame)
{
    auto *composite = new wxDataObjectComposite();
    composite->Add(new wxFileDataObject());
    composite->Add(new wxTextDataObject());
    SetDataObject(composite);
}

wxDragResult ListDropTarget::OnEnter(wxCoord x, wxCoord y, wxDragResult defResult)
{
    return OnDragOver(x, y, defResult);
}

wxDragResult ListDropTarget::OnDragOver(wxCoord x, wxCoord y, wxDragResult)
{
    if (m_frame->IsReorderingFiles())
    {
        m_frame->UpdateReorderIndicator(wxPoint(x, y));
        return wxDragMove;
    }
    m_frame->HideReorderIndicator();
    return wxDragCopy;
}

void ListDropTarget::OnLeave()
{
    m_frame->HideReorderIndicator();
}

wxDragResult ListDropTarget::OnData(wxCoord x, wxCoord y, wxDragResult defResult)
{
    if (m_frame->IsReorderingFiles())
    {
        m_frame->CompleteReorderDrag(wxPoint(x, y));
        return wxDragMove;
    }

    if (!GetData())
    {
        return wxDragNone;
    }

    auto *composite = static_cast<wxDataObjectComposite *>(GetDataObject());
    auto *filesObject = static_cast<wxFileDataObject *>(composite->GetObject(wxDF_FILENAME));
    if (filesObject != nullptr)
    {
        m_frame->AddFiles(filesObject->GetFilenames());
    }
    return defResult;
}

// Decodes one line of a script's raw stdout/stderr bytes. Scripts that don't explicitly opt
// into UTF-8 (most of the bundled ones don't) fall back to whatever their runtime's default
// text encoding is once stdout isn't a real console - for a PyInstaller-built Python exe (or
// cmd.exe/powershell.exe) on a Cyrillic Windows install that's CP1251 (GetACP()), not UTF-8,
// and decoding it as UTF-8/Latin-1 (what wxConvAuto falls back to without a BOM) produces
// mojibake. Try strict UTF-8 first - so a script that does opt in still decodes correctly -
// and only fall back to the process's ANSI code page if the bytes aren't valid UTF-8.
#ifdef _WIN32
static wxString DecodeScriptBytes(const std::string &bytes)
{
    if (bytes.empty())
    {
        return wxString();
    }

    UINT codePage = CP_UTF8;
    int wideLength = ::MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, bytes.data(), (int)bytes.size(), nullptr, 0);
    if (wideLength <= 0)
    {
        codePage = ::GetACP();
        wideLength = ::MultiByteToWideChar(codePage, 0, bytes.data(), (int)bytes.size(), nullptr, 0);
    }
    if (wideLength <= 0)
    {
        return wxString::FromUTF8(bytes.c_str(), bytes.size());
    }

    std::wstring wide(static_cast<size_t>(wideLength), L'\0');
    ::MultiByteToWideChar(codePage, codePage == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, bytes.data(), (int)bytes.size(),
                           &wide[0], wideLength);
    return wxString(wide.c_str());
}
#else
static wxString DecodeScriptBytes(const std::string &bytes)
{
    return wxString::FromUTF8(bytes.c_str(), bytes.size());
}
#endif

// A script can report its own progress by printing a line of the form "PROGRESS: <0-100>"
// (an optional trailing '%' is allowed) on its own -- e.g. "PROGRESS: 42" or "PROGRESS: 100%".
// Recognized lines are consumed for the toolbar progress bar instead of being echoed to the
// console panel; every other line is printed exactly as before. Deliberately just this one
// tiny convention rather than a real terminal: it survives the same byte-level line reader
// already used for the console panel, with no new I/O machinery.
static bool TryParseProgressLine(const wxString &line, double &fractionOut)
{
    wxString trimmed = line;
    trimmed.Trim(true).Trim(false);
    if (!trimmed.StartsWith("PROGRESS:"))
    {
        return false;
    }
    wxString valueText = trimmed.Mid(9);
    valueText.Trim(true).Trim(false);
    if (valueText.EndsWith("%"))
    {
        valueText.RemoveLast();
    }
    double percent = 0.0;
    if (!valueText.ToCDouble(&percent))
    {
        return false;
    }
    fractionOut = std::clamp(percent / 100.0, 0.0, 1.0);
    return true;
}

bool ScriptProcess::DrainStream(wxInputStream *stream, std::string &buffer, bool &crPending, int &escState,
                                std::string &escParams, bool isError)
{
    bool readAnything = false;

    // IsInputAvailable()/IsErrorAvailable() are the non-blocking checks: each guarantees at
    // least one byte is ready, so a single GetC() per iteration can never block. Reading a
    // whole line at once (the old code's ReadLine()) could block forever on a line the child
    // hasn't finished writing yet - that's the bug this rewrite fixes.
    while (isError ? IsErrorAvailable() : IsInputAvailable())
    {
        const char c = stream->GetC();
        if (stream->LastRead() == 0)
        {
            break;
        }
        readAnything = true;

        // ESC (0x1B) can't occur inside a multi-byte UTF-8 or ANSI-code-page character, so
        // filtering escape sequences byte by byte, before decoding, is safe.
        if (escState != kEscNone || c == '\x1b')
        {
            ConsumeEscapeByte(c, escState, escParams, buffer, crPending, isError);
            continue;
        }
        if (c == '\f')
        {
            BeginNewScreen(buffer, crPending, isError);
            continue;
        }

        if (c == '\r')
        {
            // A lone '\r' is how tools like ffmpeg overwrite their own status line in a real
            // console. Flush whatever's buffered so far as a provisional update right away
            // instead of waiting for a '\n' that may not arrive until the whole run finishes --
            // see AppendConsoleLine. If this actually turns out to be a normal Windows "\r\n"
            // line ending, the '\n' branch below sees crPending and knows not to double-flush.
            const wxString decoded = DecodeScriptBytes(buffer);
            double fraction = 0.0;
            if (TryParseProgressLine(decoded, fraction))
            {
                m_frame->OnScriptProgressLine(m_fileIndex, fraction);
            }
            else
            {
                m_frame->AppendConsoleLine(this, m_label, decoded, isError, /*provisional=*/true);
            }
            buffer.clear();
            crPending = true;
        }
        else if (c == '\n')
        {
            if (!buffer.empty() || !crPending)
            {
                const wxString decoded = DecodeScriptBytes(buffer);
                double fraction = 0.0;
                if (TryParseProgressLine(decoded, fraction))
                {
                    m_frame->OnScriptProgressLine(m_fileIndex, fraction);
                }
                else
                {
                    m_frame->AppendConsoleLine(this, m_label, decoded, isError, /*provisional=*/false);
                }
            }
            else
            {
                // Buffer's empty and the last thing we saw was a '\r' we already displayed:
                // this '\n' is just completing a normal "\r\n" ending, not a genuine blank
                // line, so there's nothing new to show -- just close the open line.
                m_frame->CloseConsoleLine(this, isError);
            }
            buffer.clear();
            crPending = false;
        }
        else
        {
            buffer += c;
            crPending = false;
        }
    }

    return readAnything;
}

void ScriptProcess::ConsumeEscapeByte(char c, int &escState, std::string &escParams, std::string &buffer,
                                      bool &crPending, bool isError)
{
    switch (escState)
    {
    case kEscNone: // c is the ESC itself
        escState = kEscStart;
        return;
    case kEscStart:
        if (c == '[')
        {
            escState = kEscCsi;
            escParams.clear();
        }
        else if (c == ']')
        {
            escState = kEscOsc;
        }
        else
        {
            escState = kEscNone;
            if (c == 'c')
            {
                BeginNewScreen(buffer, crPending, isError);
            }
        }
        return;
    case kEscCsi:
        // Parameter (0x30-0x3F) and intermediate (0x20-0x2F) bytes; anything from 0x40 up is
        // the final byte that names the command.
        if (c >= 0x20 && c <= 0x3F)
        {
            if (escParams.size() < 32)
            {
                escParams += c;
            }
            return;
        }
        escState = kEscNone;
        if ((c == 'H' || c == 'f') &&
            (escParams.empty() || escParams == "1" || escParams == ";" || escParams == "1;1"))
        {
            BeginNewScreen(buffer, crPending, isError);
        }
        else if (c == 'J' && (escParams == "2" || escParams == "3"))
        {
            BeginNewScreen(buffer, crPending, isError);
        }
        return;
    case kEscOsc:
        if (c == '\x07')
        {
            escState = kEscNone;
        }
        else if (c == '\x1b')
        {
            escState = kEscStart; // ESC \ (string terminator) -- the '\\' is then dropped above
        }
        return;
    default:
        escState = kEscNone;
        return;
    }
}

void ScriptProcess::BeginNewScreen(std::string &buffer, bool &crPending, bool isError)
{
    // A partial line written before the "home"/"clear" still belongs to the old screen.
    if (!buffer.empty())
    {
        m_frame->AppendConsoleLine(this, m_label, DecodeScriptBytes(buffer), isError, /*provisional=*/false);
        buffer.clear();
    }
    crPending = false;
    m_frame->ResetConsoleScreen(this);
}

void ScriptProcess::NudgeStalledInput()
{
    // Best-effort: if the child never reads its stdin, this byte just sits unread in the
    // pipe until the process exits, which is harmless - we don't need to know whether the
    // stall is really an input() call or just a slow operation before the next print().
    wxOutputStream *stdinStream = GetOutputStream();
    if (stdinStream == nullptr || !stdinStream->IsOk())
    {
        return;
    }
    static const char kNewline = '\n';
    stdinStream->Write(&kNewline, 1);
}

bool ScriptProcess::PumpOutput()
{
    const bool readOutput = DrainStream(GetInputStream(), m_stdoutBuffer, m_stdoutCrPending, m_stdoutEscState,
                                        m_stdoutEscParams, false);
    const bool readError = DrainStream(GetErrorStream(), m_stderrBuffer, m_stderrCrPending, m_stderrEscState,
                                       m_stderrEscParams, true);
    const bool readAnything = readOutput || readError;

    // A script that prints a prompt with no trailing newline and then blocks reading stdin
    // (Python's input(), a batch file's PAUSE, ...) leaves exactly this behind: a buffered
    // partial line that stops growing. A few idle polls in a row is the signal to nudge it.
    if (!readAnything && (!m_stdoutBuffer.empty() || !m_stderrBuffer.empty()))
    {
        if (++m_stallPolls >= kStallPollsBeforeNudge && m_nudgesSent < kMaxNudges)
        {
            NudgeStalledInput();
            ++m_nudgesSent;
            m_stallPolls = 0;
        }
    }
    else
    {
        m_stallPolls = 0;
    }

    return readAnything;
}

void ScriptProcess::FlushRemaining()
{
    // Routed through the owner-aware overload (provisional=false) so a leftover partial line
    // still sitting in the buffer at exit -- e.g. ffmpeg's last progress update, never
    // followed by a '\n' -- replaces its own last console line instead of appending a stray
    // duplicate. OnScriptProcessFinished clears the open-line tracking regardless right after.
    if (!m_stdoutBuffer.empty())
    {
        m_frame->AppendConsoleLine(this, m_label, DecodeScriptBytes(m_stdoutBuffer), false, false);
        m_stdoutBuffer.clear();
    }
    if (!m_stderrBuffer.empty())
    {
        m_frame->AppendConsoleLine(this, m_label, DecodeScriptBytes(m_stderrBuffer), true, false);
        m_stderrBuffer.clear();
    }
}

void ScriptProcess::OnTerminate(int, int status)
{
    while (PumpOutput())
    {
    }
    FlushRemaining();
    m_frame->OnScriptProcessFinished(this, m_fileIndex, status);
    delete this;
}

// Non-blocking: IsInputAvailable()/IsErrorAvailable() each guarantee at least one byte is
// ready, so a single GetC() per iteration can never block -- same reasoning as
// ScriptProcess::DrainStream. Safe (and necessary) to call repeatedly while the child is still
// running: see the class comment above for why this can't just wait for OnTerminate instead.
void ModelListProcess::PollOutput()
{
    wxInputStream *stdoutStream = GetInputStream();
    while (stdoutStream != nullptr && IsInputAvailable())
    {
        const char c = stdoutStream->GetC();
        if (stdoutStream->LastRead() == 0)
        {
            break;
        }
        m_stdoutBuffer += c;
    }

    wxInputStream *stderrStream = GetErrorStream();
    while (stderrStream != nullptr && IsErrorAvailable())
    {
        const char c = stderrStream->GetC();
        if (stderrStream->LastRead() == 0)
        {
            break;
        }
        m_stderrBuffer += c;
    }
}

void ModelListProcess::OnTerminate(int, int status)
{
    PollOutput();
    m_frame->OnModelListFetched(m_translator, status, m_apiKey, DecodeScriptBytes(m_stdoutBuffer), DecodeScriptBytes(m_stderrBuffer));
    m_frame->UnregisterModelListFetch(this);
    delete this;
}

#ifdef _WIN32
// Command-line mode: "SRTranslate.exe a.srt b.srt" translates the given files in a console
// instead of opening the window -- the same as running SRTranslate.py on them directly.
// The packaged script (resources\py_scripts\SRTranslate.exe) is started with this exe's
// folder as its cwd, so it uses the GUI's own settings.ini, key files and logs\.
namespace CliMode
{
// Returns an inheritable duplicate of a std handle of this process, or opens the console
// device (CONIN$/CONOUT$) when the handle isn't set -- a GUI-subsystem process attached to
// a console only gets real std handles when the caller redirected them.
HANDLE InheritableStdHandle(DWORD stdId, const wchar_t *consoleDevice, bool input)
{
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE current = GetStdHandle(stdId);
    if (current != nullptr && current != INVALID_HANDLE_VALUE)
    {
        HANDLE duplicate = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), current, GetCurrentProcess(), &duplicate, 0, TRUE,
                            DUPLICATE_SAME_ACCESS))
        {
            return duplicate;
        }
    }
    return CreateFileW(consoleDevice, input ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE),
                       FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
}

// Error output: into the caller's terminal, or a message box when there is none.
void ReportError(bool attached, const wxString &text)
{
    if (!attached)
    {
        MessageBoxW(nullptr, text.wc_str(), L"SRTranslate", MB_OK | MB_ICONERROR);
        return;
    }
    HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    if (out == nullptr || out == INVALID_HANDLE_VALUE)
    {
        out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          nullptr, OPEN_EXISTING, 0, nullptr);
    }
    const wxString line = "\n[ERROR]: " + text + "\n";
    DWORD written = 0;
    DWORD mode = 0;
    if (GetConsoleMode(out, &mode))
    {
        WriteConsoleW(out, line.wc_str(), static_cast<DWORD>(line.length()), &written, nullptr);
    }
    else
    {
        const wxScopedCharBuffer utf8 = line.utf8_str();
        WriteFile(out, utf8.data(), static_cast<DWORD>(utf8.length()), &written, nullptr);
    }
}

// Runs the translator on the given files and returns its exit code.
int Run(const wxArrayString &args)
{
    // Typed in a terminal: the translator writes into that terminal. Launched without one
    // (files dropped onto the exe in Explorer, a shortcut): the translator -- a console
    // program -- gets a console of its own from Windows, exactly as when it's started
    // directly, so the default terminal app (e.g. Windows Terminal) hosts it. AllocConsole()
    // here would instead always open a legacy conhost window.
    const bool attached = AttachConsole(ATTACH_PARENT_PROCESS) != FALSE;

    const wxFileName exeFile(wxStandardPaths::Get().GetExecutablePath());
    const wxString appRoot = exeFile.GetPath();
    const wxString scriptExe = exeFile.GetPathWithSep() + "resources" + wxFILE_SEP_PATH + "py_scripts" +
                               wxFILE_SEP_PATH + exeFile.GetName() + ".exe";

    int exitCode = 1;
    if (!wxFileExists(scriptExe))
    {
        ReportError(attached, "Packaged translator not found. Run build.cmd first.\n" + scriptExe);
    }
    else
    {
        // Relative paths are resolved against the caller's cwd before the child gets
        // the app root as its own cwd.
        wxString commandLine = "\"" + scriptExe + "\"";
        for (const wxString &arg : args)
        {
            wxFileName file(arg);
            file.MakeAbsolute();
            commandLine += " \"" + file.GetFullPath() + "\"";
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        HANDLE in = nullptr, out = nullptr, err = nullptr;
        DWORD creationFlags = CREATE_NEW_CONSOLE;
        BOOL inheritHandles = FALSE;
        if (attached)
        {
            // The shell doesn't wait for a GUI exe and reads the keyboard itself, so the
            // child gets an empty pipe as its input -- that also skips the script's "Press
            // any key" pause (NUL won't do: Python reports it as a tty).
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            HANDLE writeEnd = nullptr;
            if (CreatePipe(&in, &writeEnd, &sa, 0))
            {
                CloseHandle(writeEnd);
            }
            out = InheritableStdHandle(STD_OUTPUT_HANDLE, L"CONOUT$", false);
            err = InheritableStdHandle(STD_ERROR_HANDLE, L"CONOUT$", false);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = in;
            si.hStdOutput = out;
            si.hStdError = err;
            creationFlags = 0;
            inheritHandles = TRUE;
        }

        std::wstring mutableCommandLine = commandLine.ToStdWstring();
        if (CreateProcessW(nullptr, &mutableCommandLine[0], nullptr, nullptr, inheritHandles, creationFlags,
                           nullptr, appRoot.wc_str(), &si, &pi))
        {
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD code = 1;
            GetExitCodeProcess(pi.hProcess, &code);
            exitCode = static_cast<int>(code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        else
        {
            ReportError(attached, wxString::Format("Unable to start the translator (error %lu).", GetLastError()));
        }

        for (HANDLE handle : {in, out, err})
        {
            if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
            {
                CloseHandle(handle);
            }
        }
    }

    if (attached)
    {
        FreeConsole();
    }
    return exitCode;
}
} // namespace CliMode
#endif

class CFormsApp : public wxApp
{
public:
    bool OnInit() override
    {
#ifdef _WIN32
        if (argc > 1)
        {
            wxArrayString files;
            for (int i = 1; i < argc; ++i)
            {
                files.Add(argv[i]);
            }
            m_cliExitCode = CliMode::Run(files);
            m_cliMode = true;
            return true;
        }
#endif
#ifdef _WIN32
        // Enables wx's own MSW dark-mode support (available since wx 3.3), which is what
        // actually drives the native header control's built-in dark custom-draw logic
        // (wxMSWHeaderCtrl checks wxMSWDarkMode::IsActive() internally) -- our own manual
        // uxtheme/registry-based dark mode calls never set this flag, so it stayed off.
        MSWEnableDarkMode();
#endif
        auto *frame = new MainFrame();
        frame->Show(true);
        return true;
    }

    // In command-line mode there's no window and no event loop: the work is already done
    // in OnInit(), and the translator's exit code becomes this process's exit code.
    int OnRun() override
    {
        return m_cliMode ? m_cliExitCode : wxApp::OnRun();
    }

private:
    bool m_cliMode = false;
    int m_cliExitCode = 0;
};

wxIMPLEMENT_APP(CFormsApp);
