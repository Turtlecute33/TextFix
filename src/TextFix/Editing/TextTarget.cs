// SPDX-License-Identifier: GPL-3.0-only
using TextFix.Core;
using TextFix.Interop;

namespace TextFix.Editing;

internal enum CaptureMode
{
    /// <summary>The user had text selected, and only that text is fixed.</summary>
    Selection,

    /// <summary>Nothing was selected, so the whole field was selected and is fixed as a unit.</summary>
    WholeText,
}

internal sealed class TextCapture
{
    internal required string Text { get; init; }
    internal required CaptureMode Mode { get; init; }
    internal required nint Foreground { get; init; }
    internal required nint Focus { get; init; }
    /// <summary>
    /// The clipboard as it was before the probe. Always taken: a capture that ends with no paste
    /// puts it back, also when the user turned off the restore after a paste.
    /// </summary>
    internal ClipboardSnapshot? Saved { get; init; }
    internal RECT CaretRect { get; init; }

    /// <summary>
    /// The clipboard sequence number once the capture was done. Anything else on the clipboard by
    /// the time the request comes back was put there by someone else - most likely the user.
    /// </summary>
    internal uint ClipboardSequence { get; init; }
}

internal enum ReplaceOutcome
{
    Pasted,
    FocusChanged,
    /// <summary>Windows refused to inject keys, almost always an elevated target window.</summary>
    Blocked,
    Failed,
}

/// <param name="MaxChars">
/// The most text worth reading off the clipboard, in UTF-16 code units. One more than the caller's
/// limit, so an oversized read is recognisably over it without being materialised in full on the
/// message thread.
/// </param>
internal sealed record CaptureOptions(
    bool AllowSelectAll,
    bool SkipPasswordFields,
    int SelectionProbeMs,
    int CopyTimeoutMs,
    int MaxChars);

/// <summary>
/// Reads the text under the caret out of whatever app has focus, and writes the fixed version
/// back. There is no Windows equivalent of Android's InputConnection, so this works the way the
/// user's own hands would: copy, then paste over the same selection.
///
/// Selection detection is the interesting part, because Windows will not tell us whether the
/// focused control has a selection. Content comparison cannot answer it (copying the same text
/// twice leaves the clipboard byte-identical) and neither can the clipboard sequence number on its
/// own (it moves for every writer on the desktop, including clipboard history and cloud sync). So
/// a unique marker is parked on the clipboard first: after the probing Ctrl+C, the marker still
/// being there means the selection was empty, and anything else is what the host copied. Only in
/// the first case does the whole-field path select everything.
/// </summary>
internal static unsafe class TextTarget
{
    internal static nint GetFocusWindow(nint foreground)
    {
        if (foreground == 0) return 0;
        uint thread = Win32.GetWindowThreadProcessId(foreground, out _);
        if (thread == 0) return 0;
        var info = new GUITHREADINFO { cbSize = (uint)sizeof(GUITHREADINFO) };
        return Win32.GetGUIThreadInfo(thread, ref info) ? info.hwndFocus : 0;
    }

    /// <summary>
    /// The caret rectangle in screen coordinates, or an empty rectangle when the focused app does
    /// not publish one (Chromium and most Electron apps do not). Used only to place the indicator.
    /// </summary>
    internal static RECT GetCaretRect(nint foreground)
    {
        if (foreground == 0) return default;
        uint thread = Win32.GetWindowThreadProcessId(foreground, out _);
        if (thread == 0) return default;
        var info = new GUITHREADINFO { cbSize = (uint)sizeof(GUITHREADINFO) };
        if (!Win32.GetGUIThreadInfo(thread, ref info)) return default;
        if (info.hwndCaret == 0 || info.rcCaret.IsEmpty) return default;

        var topLeft = new POINT { X = info.rcCaret.Left, Y = info.rcCaret.Top };
        var bottomRight = new POINT { X = info.rcCaret.Right, Y = info.rcCaret.Bottom };
        if (!Win32.ClientToScreen(info.hwndCaret, ref topLeft)) return default;
        if (!Win32.ClientToScreen(info.hwndCaret, ref bottomRight)) return default;
        return new RECT
        {
            Left = topLeft.X,
            Top = topLeft.Y,
            Right = Math.Max(bottomRight.X, topLeft.X + 1),
            Bottom = Math.Max(bottomRight.Y, topLeft.Y + 1),
        };
    }

    /// <summary>
    /// A snapshot that the cleanup of the last capture could not put back, because another
    /// process held the clipboard. The caller tries again; the snapshot is the only copy.
    /// </summary>
    internal static ClipboardSnapshot? FailedRestore { get; private set; }

    /// <summary>
    /// The snapshot of a capture that failed after it sent a copy. The host can still answer
    /// that copy, after the cleanup put the clipboard back. The caller looks one more time
    /// later (see FixService.SettleLateCopy).
    /// </summary>
    internal static ClipboardSnapshot? LateCopy { get; private set; }

    internal static bool TryCapture(nint owner, CaptureOptions options, out TextCapture? capture, out string error)
    {
        capture = null;
        error = string.Empty;
        FailedRestore = null;
        LateCopy = null;

        nint foreground = Win32.GetForegroundWindow();
        if (foreground == 0)
        {
            error = "No window has focus.";
            return false;
        }
        // A window of TextFix: the tray menu while it is open, for example. A copy from there
        // would wait for an answer that does not come.
        Win32.GetWindowThreadProcessId(foreground, out uint processId);
        if (processId == (uint)Environment.ProcessId)
        {
            error = "Switch to the app with your text first.";
            return false;
        }
        nint focus = GetFocusWindow(foreground);
        RECT caret = GetCaretRect(foreground);

        if (options.SkipPasswordFields && LooksLikePasswordField(focus))
        {
            error = "That looks like a password field, so nothing was sent.";
            return false;
        }

        if (IsTerminal(foreground))
        {
            // Ctrl+C in a console is an interrupt, not a copy: with nothing selected the probe
            // would stop whatever the user has running, and the whole-field read would send it
            // twice more.
            error = "TextFix does not work in terminal windows.";
            return false;
        }

        // Before the clipboard is touched, so these two exits have nothing to put back.
        Keystrokes.ClearSendBlocked();
        if (!Keystrokes.WaitForKeysUp(Keystrokes.HotkeyReleaseWaitMs))
        {
            error = "Release the hotkey, then try again. Nothing was changed.";
            return false;
        }
        // The wait can be long, and the keys below go to the focus. It must still be the window
        // and the control that passed the checks above.
        if (!Focused(foreground, focus))
        {
            error = "Focus changed before TextFix could read the text.";
            return false;
        }

        // Taken after the wait: a copy that the user made in that time is in the snapshot.
        ClipboardSnapshot? saved = ClipboardBridge.Snapshot(owner);
        if (saved == null)
        {
            // Going on would put the probe marker over a clipboard there is no copy of.
            error = "Could not use the clipboard. Another app may be holding it.";
            return false;
        }
        // True after a probe marker went onto the clipboard.
        bool wrote = false;
        // True after a copy went out. The host can answer it at any time after that.
        bool copySent = false;
        // True after Ctrl+A went out. A failure after that must not leave the field selected:
        // with all the text selected, the next key that the user types would replace it.
        bool selectedAll = false;
        // True when the focus moved before Ctrl+A could go out.
        bool focusLost = false;
        // True when each copy of the whole field gave a different text.
        bool unsettled = false;

        // Every failure below happens after the clipboard has been overwritten with a probe
        // marker, so failing has to put the user's clipboard back. Nothing else in the pipeline
        // knows a capture was in progress, so the cleanup belongs here; the message is returned
        // rather than assigned because a local function cannot touch an out parameter.
        string Cleanup(string message)
        {
            if (selectedAll) CollapseSelection(foreground, focus);
            // An empty snapshot can also be content that could not be copied. A clipboard that
            // TextFix did not write to is not cleared for it.
            if ((wrote || !saved.IsEmpty) && !ClipboardBridge.RestoreOrClear(saved, owner))
            {
                FailedRestore = saved;
            }
            else if (copySent)
            {
                LateCopy = saved;
            }
            return message;
        }

        // Park a marker on the clipboard so the copy below is detectable even on a desktop with
        // other clipboard writers running.
        string probeMarker = ClipboardBridge.NewProbeMarker();
        if (!ClipboardBridge.SetText(probeMarker, owner, transient: true))
        {
            error = Cleanup("Could not use the clipboard. Another app may be holding it.");
            return false;
        }
        wrote = true;
        uint baseline = ClipboardBridge.SequenceNumber();

        if (!Keystrokes.SendCtrlChord(VK.KEY_C))
        {
            error = Cleanup(Keystrokes.LastSendBlocked
                ? "Windows blocked keyboard input to that window. It is probably running as administrator."
                : "Could not send keys to that window.");
            return false;
        }
        copySent = true;

        CaptureMode mode = CaptureMode.Selection;
        string? text = ClipboardBridge.WaitForCopy(
            probeMarker, baseline, options.SelectionProbeMs, owner, options.MaxChars);
        Log.Debug("Selection probe: " + (text == null ? "nothing selected" : text.Length + " characters"));

        if (text != null && string.IsNullOrWhiteSpace(text))
        {
            // Spaces or a line break are a selection too. Select All must not follow: the fix
            // would replace the whole field.
            error = Cleanup("The selection has no text.");
            return false;
        }

        if (text == null)
        {
            if (ClipboardBridge.HoldsCopyWithoutText(baseline))
            {
                // The copy happened, but it has no text: a picture in a document, a file in
                // Explorer. That is a selection, so Select All must not follow - it would end
                // with the whole document replaced by plain text.
                error = Cleanup("The selection has no text.");
                return false;
            }
            if (!options.AllowSelectAll)
            {
                error = Cleanup("Nothing is selected.");
                return false;
            }

            // Nothing was selected: take the whole field. Ctrl+A leaves it selected, so the paste
            // at the end replaces exactly what was read. The select-all needs a gap before the
            // copy asks for its result, or an app that handles both chords in one message batch
            // answers from the pre-selection state.
            string? ReadWholeField(int settleMs, int? chordDelayMs)
            {
                // Ctrl+A goes to the focus. If the user moved on, it would select, and the copy
                // would send, the text of another window.
                if (!Focused(foreground, focus))
                {
                    focusLost = true;
                    return null;
                }
                if (!Keystrokes.SendCtrlChord(VK.KEY_A, chordDelayMs)) return null;
                selectedAll = true;
                Thread.Sleep(settleMs);

                // A host that was slow can answer the first copy only now, with the selection and
                // not the field. The field is fully selected at this point, so the fix of that
                // text would replace all of it. The text is used only when one more copy gives
                // the same text.
                string? copied = null;
                for (int copy = 0; copy < 3; copy++)
                {
                    string marker = ClipboardBridge.NewProbeMarker();
                    if (!ClipboardBridge.SetText(marker, owner, transient: true)) return null;
                    uint mark = ClipboardBridge.SequenceNumber();
                    if (!Keystrokes.SendCtrlChord(VK.KEY_C, chordDelayMs)) return null;
                    string? answer = ClipboardBridge.WaitForCopy(
                        marker, mark, options.CopyTimeoutMs, owner, options.MaxChars);
                    // No answer to the copy that confirms: the text that came first is the answer.
                    if (answer == null || string.Equals(answer, copied, StringComparison.Ordinal)) return copied;
                    copied = answer;
                }
                unsettled = true;
                return null;
            }

            text = ReadWholeField(Keystrokes.ChordSettleMs, null);
            if (string.IsNullOrWhiteSpace(text) && !unsettled)
            {
                // One slower retry: spaced-out key events and a longer settle. It is idempotent -
                // selecting and copying twice changes nothing in the field - and it costs a few
                // hundred milliseconds only on a read that was going to fail anyway.
                Log.Debug("Whole-field read came back empty; retrying with spaced-out key events");
                text = ReadWholeField(Keystrokes.SlowChordSettleMs, Keystrokes.SlowKeyEventDelayMs);
            }
            Log.Debug("Whole-field read: " + (text == null ? "nothing" : text.Length + " characters"));
            if (string.IsNullOrWhiteSpace(text))
            {
                error = Cleanup(focusLost
                    ? "Focus changed before TextFix could read the text."
                    : unsettled
                        ? "That app answers the copy too slowly. Nothing was changed. Try again."
                        : "Could not read any text from that field.");
                return false;
            }
            mode = CaptureMode.WholeText;
        }

        // A text that came while a different window had the focus is not the text of this field.
        if (!Focused(foreground, focus))
        {
            error = Cleanup("Focus changed before TextFix could read the text.");
            return false;
        }

        capture = new TextCapture
        {
            Text = text,
            Mode = mode,
            Foreground = foreground,
            Focus = focus,
            Saved = saved,
            CaretRect = caret,
            ClipboardSequence = ClipboardBridge.SequenceNumber(),
        };
        return true;
    }

    private static bool Focused(nint foreground, nint focus)
    {
        nint now = Win32.GetForegroundWindow();
        return now == foreground && (focus == 0 || GetFocusWindow(now) == focus);
    }

    /// <summary>True when the window and the control of the capture still have the focus.</summary>
    internal static bool StillFocused(TextCapture capture) => Focused(capture.Foreground, capture.Focus);

    /// <summary>
    /// Removes the selection that Ctrl+A made, after a capture that ends with no paste. With all
    /// the text still selected, the next key that the user types would replace it.
    /// </summary>
    internal static void CollapseSelection(nint foreground, nint focus)
    {
        if (Focused(foreground, focus))
        {
            // A cancel comes from the hotkey, so its keys can be down at this moment. The focus
            // is checked again after the wait: it can change while the wait runs.
            bool keysUp = Keystrokes.WaitForKeysUp(Keystrokes.HotkeyReleaseWaitMs);
            if (keysUp && Focused(foreground, focus))
            {
                Keystrokes.CollapseSelection();
                return;
            }
        }
        // The window lost the focus, or a key that types is still down. A key from SendInput
        // would go to a different window, or would release the modifiers of the held key. The
        // control gets the key as a message.
        if (focus != 0) Keystrokes.PostRightArrow(focus);
    }

    /// <param name="pasteSequence">
    /// The clipboard sequence number just after the text went onto the clipboard, before the
    /// keys. A copy that the user makes while the keys go out then shows as a change.
    /// </param>
    internal static ReplaceOutcome Replace(
        nint owner, TextCapture capture, string replacement, bool requireSameFocus, out uint pasteSequence)
    {
        pasteSequence = 0;
        if (requireSameFocus && !StillFocused(capture)) return ReplaceOutcome.FocusChanged;

        if (!ClipboardBridge.SetText(replacement, owner, transient: true)) return ReplaceOutcome.Failed;
        pasteSequence = ClipboardBridge.SequenceNumber();

        Keystrokes.ClearSendBlocked();
        if (!Keystrokes.SendCtrlChord(VK.KEY_V))
        {
            return Keystrokes.LastSendBlocked ? ReplaceOutcome.Blocked : ReplaceOutcome.Failed;
        }
        return ReplaceOutcome.Pasted;
    }

    /// <summary>
    /// Console hosts and the terminal emulators people commonly run on Windows, by the class name
    /// of their top-level window.
    /// </summary>
    private static readonly string[] TerminalClasses =
    [
        "ConsoleWindowClass",               // conhost
        "CASCADIA_HOSTING_WINDOW_CLASS",    // Windows Terminal
        "mintty",                           // Git Bash, Cygwin, MSYS2
        "PuTTY",
        "KiTTY",
        "VirtualConsoleClass",              // ConEmu, Cmder
    ];

    private static bool IsTerminal(nint foreground)
    {
        string className = Win32.GetClassNameValue(foreground);
        return Array.Exists(TerminalClasses, name => name.Equals(className, StringComparison.Ordinal));
    }

    /// <summary>
    /// Best-effort password detection. It can only see native edit controls - a password box in a
    /// browser is indistinguishable from any other field from out here - but it costs one style
    /// read and catches Windows dialogs, installers and desktop apps.
    /// </summary>
    private static bool LooksLikePasswordField(nint focus)
    {
        if (focus == 0) return false;
        const long EsPassword = 0x0020;

        string className = Win32.GetClassNameValue(focus);
        if (className.Contains("password", StringComparison.OrdinalIgnoreCase))
        {
            Log.Debug("Refused: focused control class looks like a password field");
            return true;
        }
        bool editLike = className.Equals("Edit", StringComparison.OrdinalIgnoreCase)
            || className.StartsWith("RichEdit", StringComparison.OrdinalIgnoreCase)
            || className.StartsWith("RICHEDIT", StringComparison.Ordinal);
        if (!editLike) return false;

        long style = Win32.GetWindowLongPtr(focus, Win32.GWL_STYLE);
        return (style & EsPassword) != 0;
    }
}
