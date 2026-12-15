// SPDX-License-Identifier: GPL-3.0-only
using System.Net.NetworkInformation;
using TextFix.Ai;
using TextFix.Configuration;
using TextFix.Editing;
using TextFix.Interop;
using TextFix.Ui;

namespace TextFix.Core;

/// <summary>
/// Orchestrates one text fix: validate, read the text out of the focused app, run the request off
/// the message thread, then paste the result back. A second press while a request is in flight
/// cancels it rather than queuing another one.
///
/// Everything that touches the clipboard or synthesises keys runs on the message thread, so there
/// is exactly one writer and no lock needed around the target state.
///
/// The clipboard is the one piece of irreplaceable user data this code holds, so the rule around it
/// is absolute: a restore that has been armed is always settled before anything else is allowed to
/// touch the clipboard. <see cref="FlushPendingRestore"/> is that guarantee, and every path that
/// could otherwise drop a pending restore calls it - a second fix, a cancel, and shutdown.
/// </summary>
internal sealed class FixService
{
    internal enum State
    {
        Idle,
        Working,
    }

    internal const nuint RestoreTimerId = 21;
    internal const nuint LateCopyTimerId = 22;

    /// <summary>Shown while the capture is running, before the request has gone out.</summary>
    private const string ReadingTooltip = "TextFix - reading text...";

    /// <summary>
    /// Shown while the request is in flight. It names the cancel gesture because a second press
    /// cancelling is otherwise undiscoverable - there is nowhere else the agent could say it.
    /// </summary>
    private const string WorkingTooltip = "TextFix - fixing text... (press the hotkey again to cancel)";

    private readonly nint _hwnd;
    private readonly TrayIcon _tray;
    private readonly Func<AppConfig> _config;
    private readonly Func<string> _idleTooltip;

    private State _state = State.Idle;

    /// <summary>True while a fix runs. The tray tooltip is then the one of the fix.</summary>
    internal bool IsWorking => _indicatorShown;
    private long _token;
    private CancellationTokenSource? _cts;

    // Handed from the request thread to the message thread, read only after the completion
    // message for the matching token arrives.
    private TextCapture? _capture;
    private string _prompt = string.Empty;
    private volatile string? _resultText;
    private volatile string? _errorText;
    private volatile string? _zdrFallbackModel;
    private ClipboardSnapshot? _pendingRestore;

    /// <summary>
    /// The sequence number just after the paste, and the text of the paste. A restore that finds
    /// something different does not write: the user copied in the delay.
    /// </summary>
    private uint _pendingPasteSequence;
    private string? _pendingPasteText;

    /// <summary>
    /// The text of the capture. A host that answers a copy late puts it on the clipboard after
    /// the paste. That is not a copy by the user, so the restore still runs.
    /// </summary>
    private string? _pendingCaptureText;

    /// <summary>A restore that found the clipboard held by another process is tried again.</summary>
    private const int MaxRestoreAttempts = 5;
    private const uint RestoreRetryMs = 200;
    private int _restoreAttempts;

    /// <summary>True when this completion already showed a notice, so the ZDR notice waits.</summary>
    private bool _said;

    /// <summary>
    /// The snapshot of a capture that failed after it sent a copy, and the sequence number
    /// after the cleanup put the clipboard back.
    /// </summary>
    private ClipboardSnapshot? _lateCopy;
    private uint _lateCopySequence;

    /// <summary>The model of a ZDR notice that had to wait. A later fix shows it.</summary>
    private string? _owedZdrNotice;

    /// <summary>True while an indicator is on screen, so every exit path can take it down again.</summary>
    private bool _indicatorShown;

    /// <summary>When the last fix pasted its text, in <see cref="Environment.TickCount64"/> ms.</summary>
    private long? _pastedAt;
    private const long PasteSettleMs = 300;

    internal FixService(nint hwnd, TrayIcon tray, Func<AppConfig> config, Func<string> idleTooltip)
    {
        _hwnd = hwnd;
        _tray = tray;
        _config = config;
        _idleTooltip = idleTooltip;
    }

    internal void Start(int actionIndex)
    {
        // A second press is a cancel, not a second request: the first one still owns the caret.
        if (_state == State.Working)
        {
            Cancel();
            return;
        }
        // The paste of the last fix can still be in progress: the host reads the clipboard in
        // this time. A press now is most often a cancel that came late. A new capture would
        // restore the clipboard early and send Ctrl+C into an app that is still pasting.
        if (_pastedAt is long pastedAt && Environment.TickCount64 - pastedAt < PasteSettleMs) return;

        // The previous fix may still have a clipboard restore sitting on the timer. Taking a
        // snapshot now would record our own output as "what the user was holding", and arming a
        // second restore would silently drop the first - so settle the old one before anything
        // here is allowed near the clipboard.
        FlushPendingRestore();

        AppConfig config = _config();
        if (actionIndex < 0 || actionIndex >= config.Actions.Count) return;
        FixActionConfig action = config.Actions[actionIndex];
        if (!action.Enabled)
        {
            Notify("Action disabled", "Enable it in TextFix settings.", isError: false);
            return;
        }

        AiProvider provider = config.ProviderValue;
        string apiKey = string.Empty;
        string model = string.Empty;
        if (!config.DryRun)
        {
            apiKey = SecretStore.GetApiKey(provider);
            if (apiKey.Length == 0)
            {
                if (SecretStore.LastReadFailed)
                {
                    Notify("API key not read", "TextFix could not decrypt the saved key. Save the key again in TextFix settings.", isError: true);
                }
                else
                {
                    Notify("No API key", "Add your " + provider.DisplayName() + " key in TextFix settings.", isError: true);
                }
                return;
            }
            string? resolved = config.ResolveModel(action);
            if (resolved == null)
            {
                Notify("No model selected", "Pick a model in TextFix settings.", isError: true);
                return;
            }
            model = resolved;
            if (!IsNetworkAvailable())
            {
                Notify("Offline", "TextFix needs a connection to fix text.", isError: true);
                return;
            }

            // The request is committed from here on, so overlap the TLS handshake with the
            // clipboard round trip below instead of charging it to the user's wait.
            AiClient.Prewarm(provider);
        }

        // Feedback *before* the capture rather than after it. The whole-field path spends the
        // better part of a second in clipboard round trips, and a hotkey that changes nothing on
        // screen for that long reads as a dead key. The indicator starts in its quiet form -
        // still, dim dots - and is promoted once the request is actually in flight, so the
        // two questions the user has at those two moments ("did my key register?" and "is it
        // stuck?") each get their own answer.
        nint foreground = Win32.GetForegroundWindow();
        ShowIndicator(config, TextTarget.GetCaretRect(foreground), foreground, working: false);

        var options = new CaptureOptions(
            AllowSelectAll: action.WholeTextWhenNoSelection,
            SkipPasswordFields: config.SkipPasswordFields,
            SelectionProbeMs: config.SelectionProbeMs,
            CopyTimeoutMs: config.CopyTimeoutMs,
            // One character past the limit is all we ever need to read: the check below rejects
            // anything that long, and the cap is what stops a 200 MB clipboard being turned into
            // a string on the message thread just to discover it was never going to fit.
            MaxChars: config.MaxInputLength + 1);

        if (!TextTarget.TryCapture(_hwnd, options, out TextCapture? capture, out string captureError) || capture == null)
        {
            // TryCapture has already put the clipboard back; it is the only code that knows how
            // far the probe got. If the clipboard was busy then, the timer tries again.
            RestoreOrRetry(TextTarget.FailedRestore);
            WatchForLateCopy(TextTarget.LateCopy, config.CopyTimeoutMs);
            HideIndicator();
            Notify("Nothing fixed", captureError, isError: true);
            return;
        }

        if (capture.Text.Length > config.MaxInputLength)
        {
            HideIndicator();
            // No request ran, so there was no time for a copy by the user. The check for one
            // would fail here: it compares with a text that was read only up to the limit.
            RestoreAfterCapture(capture, checkUserCopy: false);
            Notify("Too much text", "That is more than " + config.MaxInputLength + " characters.", isError: true);
            return;
        }

        _capture = capture;
        _prompt = string.IsNullOrWhiteSpace(action.Prompt) ? Defaults.FixPrompt : action.Prompt.Trim();
        _resultText = null;
        _errorText = null;
        _zdrFallbackModel = null;
        _state = State.Working;
        long token = ++_token;

        // The request goes out now, so promote the indicator to its moving form. It stays where
        // it is and does not come in again.
        ShowIndicator(config, capture.CaretRect, capture.Foreground, working: true);

        if (config.DryRun)
        {
            // Nothing leaves the machine: an obviously-transformed result proves the capture and
            // paste halves work in this app, which is the part that varies between hosts.
            _resultText = capture.Text.ToUpperInvariant();
            Log.Info("Dry run: " + capture.Text.Length + " characters, mode " + capture.Mode);
            Win32.PostMessage(_hwnd, WM.FIX_COMPLETE, (nuint)token, 0);
            return;
        }

        var request = new AiRequest(
            ApiKey: apiKey,
            Model: model,
            SystemPrompt: _prompt,
            Provider: provider,
            UseZeroDataRetention: config.ZeroDataRetention,
            DisableReasoning: !config.AllowReasoning,
            TotalBudgetMs: config.RequestBudgetMs);

        var cts = new CancellationTokenSource();
        _cts = cts;
        string input = capture.Text;

        _ = Task.Run(async () =>
        {
            string? resultText = null;
            string? errorText = null;
            string? zdrFallbackModel = null;
            try
            {
                AiResult result = await AiClient.FixTextAsync(input, request, cts.Token).ConfigureAwait(false);
                resultText = result.Text;
                if (result.FellBackFromZdr) zdrFallbackModel = request.Model;
            }
            catch (OperationCanceledException)
            {
                // The user asked for it; nothing to report.
            }
            catch (Exception e)
            {
                Log.Warn("Text fix failed: " + AiErrors.Scrub(e.GetType().Name + ": " + e.Message));
                errorText = AiErrors.UserFacing(e, "Could not fix that text.");
            }
            finally
            {
                // A cancelled request can end after the next one started. Its token is old then,
                // and it must not write its result or its error into the fields of the new one.
                if (Volatile.Read(ref _token) == token)
                {
                    _resultText = resultText;
                    _errorText = errorText;
                    _zdrFallbackModel = zdrFallbackModel;
                }
                // Hand control back to the message thread; it owns the clipboard and the caret.
                Win32.PostMessage(_hwnd, WM.FIX_COMPLETE, (nuint)token, 0);
            }
        });
    }

    internal void Cancel()
    {
        if (_state != State.Working) return;
        _token++; // invalidates the in-flight completion message
        _cts?.Cancel();
        _cts = null;
        _state = State.Idle;
        HideIndicator();
        // Belt and braces: Start already settles any pending restore before it reaches Working,
        // so this should find nothing. It is here so the invariant survives a future edit that
        // reorders the two.
        FlushPendingRestore();
        RestoreAfterCapture(_capture);
        _capture = null;
    }

    /// <summary>Runs on the message thread once the request thread has posted its result.</summary>
    internal void Complete(long token)
    {
        if (token != _token || _state != State.Working) return; // stale or cancelled

        string? fallbackModel = _zdrFallbackModel ?? _owedZdrNotice;
        _said = false;
        CompleteRequest();

        // There is one balloon, and a new notice replaces the one before it. The zero-data-retention
        // notice is shown one time for each model, so it goes last and only when this fix has
        // nothing else to say. If not, it stays for the next fix.
        // Not while notices are off: the notice is shown one time for each model, and a notice
        // that nobody saw must still come when the user turns them on.
        if (fallbackModel == null) return;
        if (_said || !_config().NotifyOnError)
        {
            _owedZdrNotice = fallbackModel;
            return;
        }
        _owedZdrNotice = null;
        if (AiClient.ShouldWarnAboutZdrFallback(fallbackModel))
        {
            Notify(
                "Zero data retention unavailable",
                "No zero-retention route for " + fallbackModel + ". TextFix used a provider that does not keep your text for training.",
                isError: false);
        }
    }

    private void CompleteRequest()
    {
        _state = State.Idle;
        _cts = null;
        HideIndicator();

        TextCapture? capture = _capture;
        _capture = null;
        AppConfig config = _config();

        if (_errorText is string error)
        {
            RestoreAfterCapture(capture);
            Notify("Text fix failed", error, isError: true);
            return;
        }
        if (_resultText == null || capture == null)
        {
            // Cancelled between the post and here.
            RestoreAfterCapture(capture);
            return;
        }

        // Unwrap first: a prompt that fences its input in tags sometimes gets tags back.
        string answer = AiText.Sanitize(AiText.Unwrap(_resultText, _prompt));
        _resultText = null;
        if (answer.Length == 0)
        {
            RestoreAfterCapture(capture);
            Notify("Text fix failed", "The model returned nothing usable.", isError: true);
            return;
        }
        if (answer.Length > AiText.OutputLimit(capture.Text.Length))
        {
            // Refused, never cut: a shortened answer pasted over the field deletes its end.
            RestoreAfterCapture(capture);
            Notify("Text fix failed", "The answer was much longer than your text, so nothing was changed.", isError: true);
            return;
        }
        // CF_UNICODETEXT is CRLF by convention, and classic edit controls show a bare LF as
        // nothing at all, running the paragraphs together. A capture that itself came back with
        // bare LFs is from a host that uses them, and gets them back.
        bool lfOnly = capture.Text.Contains('\n') && !capture.Text.Contains("\r\n", StringComparison.Ordinal);
        answer = answer.ReplaceLineEndings(lfOnly ? "\n" : "\r\n");
        string proposed = AiText.KeepEdgeWhitespace(capture.Text, answer);
        if (string.Equals(proposed, capture.Text, StringComparison.Ordinal))
        {
            // Nothing to change. Pasting identical text would still cost the user an undo step
            // and a scroll jump, so leave the field alone - but say so, or the hotkey looks dead.
            RestoreAfterCapture(capture);
            Notify("No changes needed", "The text is already fine as it is.", isError: false);
            return;
        }

        // Something new on the clipboard since the capture is most likely the user copying while
        // the request was out. That is what they are holding now, so that is what comes back
        // after the paste, not the older snapshot.
        ClipboardSnapshot? restoreTo = capture.Saved;
        if (restoreTo != null && UserCopiedSince(capture))
        {
            restoreTo = ClipboardBridge.Snapshot(_hwnd);
            if (restoreTo == null)
            {
                // The paste would go over a copy by the user that could not be saved.
                RestoreAfterCapture(capture);
                Notify("Text fix failed", "Another app held the clipboard, so nothing was changed.", isError: true);
                return;
            }
        }

        ReplaceOutcome outcome = TextTarget.Replace(
            _hwnd, capture, proposed, config.PasteOnlyIfFocusUnchanged, out uint pasteSequence);
        switch (outcome)
        {
            case ReplaceOutcome.Pasted:
                _pastedAt = Environment.TickCount64;
                // With the restore turned off, the fixed text stays on the clipboard after the
                // paste. A paste that fails still puts the clipboard back, in the cases below.
                if (!config.RestoreClipboard) break;
                if (restoreTo != null)
                {
                    // The paste needs the clipboard to stay put for a moment: some hosts read it
                    // asynchronously after Ctrl+V returns. Restoring on a timer keeps the message
                    // thread free in the meantime.
                    _pendingRestore = restoreTo;
                    _pendingPasteSequence = pasteSequence;
                    _pendingPasteText = proposed;
                    _pendingCaptureText = capture.Text;
                    _restoreAttempts = 0;
                    Win32.SetTimer(_hwnd, RestoreTimerId, (uint)Math.Max(config.ClipboardRestoreDelayMs, 1), 0);
                }
                if (restoreTo is { Complete: false })
                {
                    Notify(
                        "Clipboard partly restored",
                        "Some clipboard content could not be copied back.",
                        isError: false);
                }
                break;

            case ReplaceOutcome.FocusChanged:
                // Ctrl+A left the whole field selected, and nothing is pasted over it.
                if (capture.Mode == CaptureMode.WholeText)
                {
                    TextTarget.CollapseSelection(capture.Foreground, capture.Focus);
                }
                // A copy made while the request was out is the user's data. The fixed text can be
                // made again; the copy cannot.
                if (UserCopiedSince(capture))
                {
                    Notify(
                        "Text not replaced",
                        "Focus changed while TextFix worked. Your clipboard was kept, so the fixed text was not.",
                        isError: false);
                    break;
                }
                // Never paste into a window the user switched to. Hand them the text instead -
                // flagged transient, because a rewrite they never asked to keep has no business
                // being archived in Win+V history or synced to their other devices.
                bool handedOver = ClipboardBridge.SetText(proposed, _hwnd, transient: true);
                // "Nothing was changed" must be true for the clipboard too.
                if (!handedOver) RestoreOrRetry(capture.Saved);
                Notify(
                    "Text not replaced",
                    !handedOver
                        ? "Focus changed while TextFix worked, and the clipboard was busy. Nothing was changed."
                        : capture.Saved is { IsEmpty: false }
                            ? "Focus changed while TextFix worked. The fixed text is on your clipboard, replacing what was there."
                            : "Focus changed while TextFix worked. The fixed text is on your clipboard.",
                    isError: !handedOver);
                break;

            case ReplaceOutcome.Blocked:
                // Replace can put the fixed text on the clipboard before it fails. Then
                // RestoreAfterCapture sees a new sequence number and does not restore.
                RestoreOrRetry(restoreTo);
                Notify(
                    "Windows blocked the paste",
                    "That window is running as administrator, so TextFix cannot type into it.",
                    isError: true);
                break;

            default:
                // Ctrl+A left the whole field selected and the paste did not go out.
                if (capture.Mode == CaptureMode.WholeText)
                {
                    TextTarget.CollapseSelection(capture.Foreground, capture.Focus);
                }
                RestoreOrRetry(restoreTo);
                Notify("Text fix failed", "Could not paste the fixed text.", isError: true);
                break;
        }
    }

    internal void OnRestoreTimer() => FlushPendingRestore(fromTimer: true);

    /// <summary>
    /// Runs a clipboard restore that is still sitting on the timer, right now.
    ///
    /// Every caller exists because the restore would otherwise be lost. A second fix would
    /// overwrite the snapshot and reset the timer; a quit would drop the WM_TIMER entirely, since
    /// GetMessage retrieves WM_QUIT well ahead of WM_TIMER in the queue's priority order. Either
    /// way the user's clipboard would be gone and our own output left sitting in its place.
    /// </summary>
    internal void FlushPendingRestore(bool fromTimer = false)
    {
        // A new fix, a cancel or a quit: the look for a late copy cannot wait for its timer.
        if (!fromTimer) SettleLateCopy();
        ClipboardSnapshot? snapshot = _pendingRestore;
        if (snapshot == null) return;
        Win32.KillTimer(_hwnd, RestoreTimerId);

        // The sequence number alone does not tell: a clipboard manager that makes the host render
        // a format moves it too. Only a clipboard that no longer holds the paste is a copy by the
        // user, and that copy stays.
        if (_pendingPasteText is string pasted
            && ClipboardBridge.SequenceNumber() != _pendingPasteSequence
            && HoldsOtherText(pasted, _pendingCaptureText))
        {
            Log.Debug("The clipboard changed after the paste; left as it is");
            ForgetPendingRestore();
            return;
        }

        if (ClipboardBridge.RestoreOrClear(snapshot, _hwnd))
        {
            ForgetPendingRestore();
            return;
        }

        // Another process holds the clipboard. On the timer there is time to try again. The
        // other callers (a new fix, a cancel, a quit) need the answer now.
        if (fromTimer && ++_restoreAttempts < MaxRestoreAttempts)
        {
            Win32.SetTimer(_hwnd, RestoreTimerId, RestoreRetryMs, 0);
            return;
        }
        ForgetPendingRestore();
        Notify(
            "Clipboard not restored",
            "Another app held the clipboard, so TextFix could not put back what you had copied.",
            isError: true);
    }

    private void ForgetPendingRestore()
    {
        _pendingRestore = null;
        _pendingPasteText = null;
        _pendingCaptureText = null;
        _restoreAttempts = 0;
    }

    /// <summary>
    /// A capture that failed can get its answer late: the host copies after TextFix put the
    /// clipboard back, and the text of the field is then what the user holds. So TextFix looks
    /// one more time, after the time that a copy gets, and puts the snapshot back again.
    /// </summary>
    private void WatchForLateCopy(ClipboardSnapshot? saved, int afterMs)
    {
        if (saved == null) return;
        _lateCopy = saved;
        _lateCopySequence = ClipboardBridge.SequenceNumber();
        Win32.SetTimer(_hwnd, LateCopyTimerId, (uint)Math.Max(afterMs, 1), 0);
    }

    internal void SettleLateCopy()
    {
        ClipboardSnapshot? saved = _lateCopy;
        if (saved == null) return;
        _lateCopy = null;
        Win32.KillTimer(_hwnd, LateCopyTimerId);
        // The sequence number also moves when a clipboard manager reads, so the text decides.
        // Only a text counts: the copy that TextFix sent gives a text, and a picture or a file
        // that came in this time is a copy by the user.
        if (ClipboardBridge.SequenceNumber() == _lateCopySequence) return;
        if (!Win32.IsClipboardFormatAvailable(Win32.CF_UNICODETEXT)) return;
        string? was = saved.Text;
        if (was != null && string.Equals(ClipboardBridge.GetText(_hwnd, was.Length + 1), was, StringComparison.Ordinal)) return;
        Log.Debug("A host answered a copy late; the clipboard is put back again");
        RestoreOrRetry(saved);
    }

    /// <summary>
    /// Puts a snapshot back now. If another process holds the clipboard at this moment, the
    /// restore timer tries again: the snapshot is the only copy of what the user had.
    /// </summary>
    private void RestoreOrRetry(ClipboardSnapshot? snapshot)
    {
        if (snapshot == null || ClipboardBridge.RestoreOrClear(snapshot, _hwnd)) return;
        _pendingRestore = snapshot;
        _pendingPasteText = null;
        _pendingCaptureText = null;
        _restoreAttempts = 0;
        Win32.SetTimer(_hwnd, RestoreTimerId, RestoreRetryMs, 0);
    }

    /// <summary>
    /// True when the clipboard holds something that is not one of the texts of TextFix. A
    /// clipboard that has text but could not be read was busy: that is not a copy by the user,
    /// and to read it as one would drop the snapshot.
    /// </summary>
    private bool HoldsOtherText(string own, string? alsoOwn)
    {
        int limit = Math.Max(own.Length, alsoOwn?.Length ?? 0) + 1;
        string? now = ClipboardBridge.GetText(_hwnd, limit);
        if (now == null) return !Win32.IsClipboardFormatAvailable(Win32.CF_UNICODETEXT);
        return !string.Equals(now, own, StringComparison.Ordinal)
            && !string.Equals(now, alsoOwn, StringComparison.Ordinal);
    }

    /// <summary>
    /// Puts the clipboard back after a capture that ended without a paste - unless something new
    /// landed on it while the request was out. That is most likely the user copying something,
    /// and it is now what they are holding; the older snapshot would overwrite it.
    /// </summary>
    private void RestoreAfterCapture(TextCapture? capture, bool checkUserCopy = true)
    {
        // Ctrl+A left the whole field selected and nothing was pasted over it. With the text
        // still selected, the next key the user types would replace all of it.
        if (capture is { Mode: CaptureMode.WholeText })
        {
            TextTarget.CollapseSelection(capture.Foreground, capture.Focus);
        }
        if (capture?.Saved == null) return;
        if (checkUserCopy && UserCopiedSince(capture))
        {
            Log.Debug("The clipboard changed during the request; left as it is");
            return;
        }
        RestoreOrRetry(capture.Saved);
    }

    /// <summary>
    /// True when the clipboard holds something new that is not the text of the capture.
    ///
    /// The sequence number alone does not tell. It also moves when a clipboard manager makes the
    /// host render a format it promised, and when the host answers a copy late, and then the
    /// clipboard still holds the captured text. To read that as a copy by the user would drop the
    /// snapshot and leave the user with the text of the field as their clipboard.
    /// </summary>
    private bool UserCopiedSince(TextCapture capture)
    {
        if (ClipboardBridge.SequenceNumber() == capture.ClipboardSequence) return false;
        return HoldsOtherText(capture.Text, null);
    }

    private void ShowIndicator(AppConfig config, RECT caret, nint foreground, bool working)
    {
        if (config.Indicator == "animation") ProgressPill.Show(caret, foreground, working);
        _indicatorShown = true;
        _tray.SetTooltip(working ? WorkingTooltip : ReadingTooltip);
    }

    private void HideIndicator()
    {
        if (!_indicatorShown) return;
        _indicatorShown = false;
        ProgressPill.Hide();
        _tray.SetTooltip(_idleTooltip());
    }

    private void Notify(string title, string message, bool isError)
    {
        if (isError) Log.Warn(title + ": " + message);
        else Log.Info(title + ": " + message);
        _said = true;
        if (_config().NotifyOnError) _tray.ShowBalloon(title, message, isError);
    }

    private static bool IsNetworkAvailable()
    {
        try
        {
            return NetworkInterface.GetIsNetworkAvailable();
        }
        catch
        {
            // If the check itself fails, let the request decide rather than blocking the feature.
            return true;
        }
    }

    internal void Dispose()
    {
        _cts?.Cancel();
        _cts = null;
    }
}
