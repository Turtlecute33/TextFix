// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// Orchestrates one text fix: validate, read the text out of the focused app, run the request off
/// the main thread, then write the result back. A second press while a request is in flight cancels
/// it rather than queuing another one.
///
/// Everything that touches the pasteboard, the Accessibility API or the keyboard runs on the main
/// thread, so there is exactly one writer and no lock around the target state. That confinement is
/// what `@unchecked Sendable` below asserts: the request task hops back through the main queue
/// before it touches anything here, and the compiler cannot see that for itself.
///
/// The pasteboard is the one piece of irreplaceable user data this code holds, so the rule around
/// it is absolute: a restore that has been scheduled is always settled before anything else is
/// allowed to touch the pasteboard. `flushPendingRestore` is that guarantee, and every path that
/// could otherwise drop one calls it - a second fix, a cancel, and the app quitting.
final class FixService {
    private enum State {
        case idle
        case working
    }

    private let config: () -> AppConfig
    private weak var statusItem: StatusItem?

    private var state = State.idle
    private var token = 0
    private var currentTask: Task<Void, Never>?
    private var capture: TextCapture?
    private var prompt = ""
    private var pendingRestore: PasteboardSnapshot?
    private var pendingRestoreWork: DispatchWorkItem?
    /// The change count just after the paste, and the text of the paste. A restore that finds
    /// something different does not write: the user copied in the delay. `captured` is the text
    /// of a pasteboard capture: a host that answers a copy late puts it on the pasteboard after
    /// the paste, and that is not a copy by the user.
    private var pendingPaste: (count: Int, text: String, captured: String?)?

    /// A capture that failed after it sent a copy, and the work that looks for the late answer.
    private var lateCopy: (saved: PasteboardSnapshot, count: Int)?
    private var lateCopyWork: DispatchWorkItem?

    /// The model of a ZDR notice that had to wait. A later fix shows it.
    private var owedZdrNotice: String?

    /// True while an indicator is on screen, so every exit path can take it down again.
    private var indicatorShown = false

    /// When the last fix replaced its text, in seconds of system uptime.
    private var replacedAt: TimeInterval?
    private static let pasteSettleSeconds: TimeInterval = 0.3

    init(config: @escaping () -> AppConfig, statusItem: StatusItem) {
        self.config = config
        self.statusItem = statusItem
    }

    // ---- start ----

    func start(actionIndex: Int) {
        // A second press is a cancel, not a second request: the first one still owns the caret.
        if state == .working {
            cancel()
            return
        }
        // The paste of the last fix can still be in progress: the host reads the pasteboard in
        // this time. A press now is most often a cancel that came late. A new capture would
        // restore the pasteboard early and copy from an app that is still pasting.
        if let replacedAt, ProcessInfo.processInfo.systemUptime - replacedAt < Self.pasteSettleSeconds {
            return
        }

        // The previous fix may still have a pasteboard restore waiting on its timer. Taking a
        // snapshot now would record our own output as "what the user was holding", and scheduling
        // a second restore would silently drop the first - so settle the old one before anything
        // here is allowed near the pasteboard.
        flushPendingRestore()
        settleLateCopy()

        let config = self.config()
        guard actionIndex >= 0, actionIndex < config.actions.count else { return }
        let action = config.actions[actionIndex]
        guard action.enabled else {
            notify("Action disabled", "Enable it in TextFix settings.", isError: false)
            return
        }

        guard TextTarget.isTrusted else {
            // The one failure worth interrupting the user for, because it is the only one they can
            // fix and the only one that makes every hotkey press do nothing.
            Permissions.promptForAccessibility()
            return
        }

        let provider = config.providerValue
        var apiKey = ""
        var model = ""
        if !config.dryRun {
            apiKey = SecretStore.apiKey(for: provider)
            guard !apiKey.isEmpty else {
                if SecretStore.lastReadFailed {
                    notify(
                        "API key not read",
                        "The keychain did not give the key to TextFix. Unlock the login keychain, or save the key again in TextFix settings.",
                        isError: true)
                } else {
                    notify("No API key", "Add your \(provider.displayName) key in TextFix settings.", isError: true)
                }
                return
            }
            guard let resolved = config.resolveModel(action) else {
                notify("No model selected", "Pick a model in TextFix settings.", isError: true)
                return
            }
            model = resolved

            // The request is committed from here on, so overlap the TLS handshake with the capture
            // below instead of charging it to the user's wait.
            AiClient.prewarm(provider)
        }

        let options = CaptureOptions(
            allowSelectAll: action.wholeTextWhenNoSelection,
            skipPasswordFields: config.skipPasswordFields,
            useAccessibilityRead: config.useAccessibilityRead,
            selectionProbeMs: config.selectionProbeMs,
            copyTimeoutMs: config.copyTimeoutMs,
            // One code unit past the limit is all that is ever worth reading: the check below
            // rejects anything that long, and the cap is what stops a 200 MB pasteboard being
            // turned into a String on the main thread just to discover it was never going to fit.
            maxUTF16: config.maxInputLength + 1,
            needsCaretRect: config.indicatorValue == .animation)

        let captured: TextCapture
        // Feedback goes up as soon as the target is known, rather than after the capture. The
        // pasteboard path spends the better part of a second in round trips, and a hotkey that
        // changes nothing on screen for that long reads as a dead key. It starts in its quiet form
        // - still, dim dots - and is promoted once the request is actually in flight.
        switch TextTarget.capture(options: options, onTargetResolved: { [weak self] caretRect in
            self?.showIndicator(config: config, caretRect: caretRect, working: false)
        }) {
        case .failed(let message):
            // capture() has already put the pasteboard back; it is the only code that knows how far
            // the probe got. The app can still answer the copy after that.
            watchForLateCopy(afterMs: config.copyTimeoutMs)
            hideIndicator()
            notify("Nothing fixed", message, isError: true)
            return
        case .captured(let result):
            captured = result
        }

        // Counted in UTF-16 code units, which is what the Windows agent counts, so one
        // maxInputLength in config.json means the same thing on both platforms.
        guard captured.text.utf16.count <= config.maxInputLength else {
            hideIndicator()
            // No request ran, so there was no time for a copy by the user. The check for one
            // would fail here: it compares with a text that was read only up to the limit.
            restoreAfterCapture(captured, checkUserCopy: false)
            notify("Too much text", "That is more than \(config.maxInputLength) characters.", isError: true)
            return
        }

        capture = captured
        let trimmedPrompt = action.prompt.trimmingCharacters(in: .whitespacesAndNewlines)
        prompt = trimmedPrompt.isEmpty ? Defaults.fixPrompt : trimmedPrompt
        state = .working
        token += 1
        let token = self.token

        // The request goes out now, so promote the indicator to its moving form. It stays where
        // it is and does not come in again.
        showIndicator(config: config, caretRect: captured.caretRect, working: true)

        if config.dryRun {
            // Nothing leaves the machine: an obviously-transformed result proves the capture and
            // replace halves work in this app, which is the part that varies between hosts.
            Log.info("Dry run: \(captured.text.utf16.count) characters, mode \(captured.mode)")
            complete(token: token, text: captured.text.uppercased(), zdrFallbackModel: nil, error: nil)
            return
        }

        let request = AiRequest(
            apiKey: apiKey,
            model: model,
            systemPrompt: prompt,
            provider: provider,
            useZeroDataRetention: config.zeroDataRetention,
            disableReasoning: !config.allowReasoning,
            totalBudgetMs: config.requestBudgetMs)

        let input = captured.text
        currentTask = Task { [weak self] in
            do {
                let result = try await AiClient.fixText(input, request)
                DispatchQueue.main.async {
                    self?.complete(
                        token: token,
                        text: result.text,
                        zdrFallbackModel: result.fellBackFromZdr ? request.model : nil,
                        error: nil)
                }
            } catch is CancellationError {
                // Normally the user asked for it, and cancel() has cleaned up: the token is then
                // stale and this does nothing. A cancel that came from the system must still end
                // the request, or the indicator and the borrowed pasteboard wait forever.
                DispatchQueue.main.async {
                    self?.complete(token: token, text: nil, zdrFallbackModel: nil, error: "The request was cancelled.")
                }
            } catch {
                Log.warn("Text fix failed: " + AiErrors.scrub("\(type(of: error)): \(error)"))
                let message = AiErrors.userFacing(error, fallback: "Could not fix that text.")
                DispatchQueue.main.async {
                    self?.complete(token: token, text: nil, zdrFallbackModel: nil, error: message)
                }
            }
        }
    }

    // ---- cancel ----

    func cancel() {
        guard state == .working else { return }
        token += 1 // invalidates the in-flight completion
        currentTask?.cancel()
        currentTask = nil
        state = .idle
        hideIndicator()
        // Belt and braces: start already settles any pending restore before it reaches .working,
        // so this should find nothing. It is here so the invariant survives a future edit that
        // reorders the two.
        flushPendingRestore()
        restoreAfterCapture(capture)
        capture = nil
    }

    // ---- finish ----

    private func complete(token: Int, text: String?, zdrFallbackModel: String?, error: String?) {
        guard token == self.token, state == .working else { return } // stale or cancelled

        state = .idle
        currentTask = nil
        hideIndicator()

        let capture = self.capture
        self.capture = nil
        let config = self.config()

        // There is one place on screen for a notice, and a new notice replaces the one before it.
        // The zero-data-retention notice is shown one time for each model, so it goes last and
        // only when this fix has nothing else to say. If not, it stays for the next fix.
        var said = false
        func tell(_ title: String, _ message: String, isError: Bool) {
            said = true
            notify(title, message, isError: isError)
        }
        defer {
            // Not while notices are off: the notice is shown one time for each model, and a
            // notice that nobody saw must still come when the user turns them on.
            if let model = zdrFallbackModel ?? owedZdrNotice {
                if said || !config.notifyOnError {
                    owedZdrNotice = model
                } else {
                    owedZdrNotice = nil
                    if AiClient.shouldWarnAboutZdrFallback(model) {
                        notify(
                            "Zero data retention unavailable",
                            "No zero-retention route for \(model). TextFix used a provider that does not keep your text for training.",
                            isError: false)
                    }
                }
            }
        }

        if let error {
            restoreAfterCapture(capture)
            tell("Text fix failed", error, isError: true)
            return
        }
        guard let text, let capture else {
            // Cancelled between the request finishing and here.
            restoreAfterCapture(capture)
            return
        }

        // Unwrap first: a prompt that fences its input in tags sometimes gets tags back.
        let answer = AiText.sanitize(AiText.unwrap(text, prompt: prompt))
        guard !answer.isEmpty else {
            restoreAfterCapture(capture)
            tell("Text fix failed", "The model returned nothing usable.", isError: true)
            return
        }
        guard answer.utf16.count <= AiText.outputLimit(inputLength: capture.text.utf16.count) else {
            // Refused, never cut: a shortened answer pasted over the field deletes its end.
            restoreAfterCapture(capture)
            tell("Text fix failed", "The answer was much longer than your text, so nothing was changed.", isError: true)
            return
        }
        let proposed = AiText.keepEdgeWhitespace(original: capture.text, answer: answer)
        guard proposed != capture.text else {
            // Nothing to change. Writing identical text would still cost the user an undo step and
            // a scroll jump, so leave the field alone - but say so, or the hotkey looks dead.
            restoreAfterCapture(capture)
            tell("No changes needed", "The text is already fine as it is.", isError: false)
            return
        }

        // What comes back after a paste. Normally the snapshot from the capture; but the
        // Accessibility path took none, and on either path something new on the pasteboard since
        // the capture is most likely the user copying while the request was out - that is what
        // they are holding now, so that is what is snapshotted, at the last moment.
        var restoreTo = capture.saved
        let outcome = TextTarget.replace(
            capture: capture,
            with: proposed,
            requireSameFocus: config.replaceOnlyIfFocusUnchanged,
            mode: config.replaceModeValue,
            beforePaste: {
                // Taken also with the restore turned off: a paste that fails puts it back.
                if restoreTo == nil || self.userCopiedSince(capture) {
                    restoreTo = PasteboardBridge.snapshot()
                }
            })

        switch outcome {
        case .replaced:
            replacedAt = ProcessInfo.processInfo.systemUptime
            // Whether the pasteboard was borrowed is a fact, not something to infer from the
            // configured mode: an Accessibility write that was refused falls back to a paste, and
            // a paste that happened needs the delay whatever asked for it.
            // With the restore turned off, the fixed text stays on the pasteboard after a paste.
            if config.restorePasteboard, let restoreTo, restoreTo.changeCount != PasteboardBridge.changeCount {
                // The paste needs the pasteboard to stay put for a moment: some hosts read it
                // asynchronously after Cmd+V returns.
                schedulePasteboardRestore(
                    restoreTo, afterMs: config.pasteboardRestoreDelayMs,
                    paste: (TextTarget.lastPasteCount, proposed, capture.source == .pasteboard ? capture.text : nil))
                if !restoreTo.complete {
                    tell(
                        "Clipboard partly restored",
                        "Some clipboard content could not be copied back.",
                        isError: false)
                }
            }

        case .focusChanged, .unconfirmed:
            // Cmd+A left the whole field selected, and nothing is pasted over it.
            if outcome == .focusChanged { collapseSelection(of: capture) }
            // Never write into a window the user switched to, or on top of a write that may still
            // land. Hand them the text instead - flagged transient, because a rewrite they never
            // asked to keep has no business being archived by a clipboard manager.
            let reason = outcome == .unconfirmed
                ? "The app did not confirm the change."
                : "Focus or the text changed while TextFix worked."
            // A copy made while the request was out is the user's data. The fixed text can be
            // made again; the copy cannot.
            if userCopiedSince(capture) {
                tell("Text not replaced", "\(reason) Your clipboard was kept, so the fixed text was not.", isError: false)
                break
            }
            let replacing = capture.saved.map { !$0.isEmpty } ?? PasteboardBridge.hasContent
            guard PasteboardBridge.setText(proposed, transient: true) else {
                tell("Text not replaced", "\(reason) The fixed text could not be put on your clipboard.", isError: true)
                break
            }
            tell(
                "Text not replaced",
                replacing
                    ? "\(reason) The fixed text is on your clipboard, replacing what was there."
                    : "\(reason) The fixed text is on your clipboard.",
                isError: false)

        case .blocked:
            restorePasteboardNow(restoreTo)
            // This code runs in a block of the main queue. An alert that runs from it stops that
            // queue until the alert closes, so the alert starts from the run loop.
            RunLoop.main.perform { Permissions.promptForAccessibility() }

        case .failed:
            collapseSelection(of: capture)
            restorePasteboardNow(restoreTo)
            tell("Text fix failed", "Could not put the fixed text back.", isError: true)
        }
    }

    // ---- pasteboard ----

    private func schedulePasteboardRestore(
        _ snapshot: PasteboardSnapshot, afterMs: Int, paste: (count: Int, text: String, captured: String?)
    ) {
        flushPendingRestore()
        pendingRestore = snapshot
        pendingPaste = paste
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.pendingRestoreWork = nil
            self.flushPendingRestore()
        }
        pendingRestoreWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + Double(max(afterMs, 1)) / 1000, execute: work)
    }

    /// Runs a pasteboard restore that is still waiting on its timer, right now.
    ///
    /// Every caller exists because the restore would otherwise be lost. A second fix would
    /// overwrite the snapshot; quitting would cancel the queued block outright. Either way the
    /// user's clipboard would be gone and our own output left sitting in its place.
    func flushPendingRestore() {
        pendingRestoreWork?.cancel()
        pendingRestoreWork = nil
        guard let snapshot = pendingRestore else { return }
        pendingRestore = nil
        let paste = pendingPaste
        pendingPaste = nil
        // The count alone does not tell: a host that reads the paste late can move it. Only a
        // pasteboard that no longer holds the paste is a copy by the user, and that copy stays.
        if let paste, PasteboardBridge.changeCount != paste.count {
            let limit = max(paste.text.utf16.count, paste.captured?.utf16.count ?? 0) + 1
            let now = PasteboardBridge.text(maxUTF16: limit)
            if now != paste.text, paste.captured == nil || now != paste.captured {
                Log.debug("The pasteboard changed after the paste; left as it is")
                return
            }
        }
        PasteboardBridge.restoreOrClear(snapshot)
    }

    /// A capture that failed can get its answer late: the app copies after TextFix put the
    /// pasteboard back, and the text of the field is then what the user holds. So TextFix looks
    /// one more time, after the time that a copy gets, and puts the snapshot back again.
    private func watchForLateCopy(afterMs: Int) {
        guard let late = TextTarget.takeLateCopy() else { return }
        settleLateCopy()
        lateCopy = late
        let work = DispatchWorkItem { [weak self] in self?.settleLateCopy() }
        lateCopyWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + Double(max(afterMs, 1)) / 1000, execute: work)
    }

    private func settleLateCopy() {
        lateCopyWork?.cancel()
        lateCopyWork = nil
        guard let late = lateCopy else { return }
        lateCopy = nil
        // Only a text: the copy that TextFix sent gives a text. A picture or a file that came
        // in this time is a copy by the user.
        if PasteboardBridge.changeCount != late.count, PasteboardBridge.holdsText {
            Log.debug("An app answered a copy late; the pasteboard is put back again")
            PasteboardBridge.restoreOrClear(late.saved)
        }
    }

    private func restorePasteboardNow(_ snapshot: PasteboardSnapshot?) {
        guard let snapshot else { return }
        PasteboardBridge.restoreOrClear(snapshot)
    }

    /// Puts the pasteboard back after a capture that ended without a paste - unless something new
    /// landed on it while the request was out. That is most likely the user copying something,
    /// and it is now what they are holding; the older snapshot would overwrite it.
    private func restoreAfterCapture(_ capture: TextCapture?, checkUserCopy: Bool = true) {
        collapseSelection(of: capture)
        guard let capture, let saved = capture.saved else { return }
        guard !checkUserCopy || !userCopiedSince(capture) else {
            Log.debug("The pasteboard changed during the request; left as it is")
            return
        }
        PasteboardBridge.restoreOrClear(saved)
    }

    /// Cmd+A left the whole field selected and nothing was pasted over it. With the text still
    /// selected, the next key that the user types would replace all of it. Only the pasteboard
    /// path sends Cmd+A; the Accessibility read selects nothing.
    private func collapseSelection(of capture: TextCapture?) {
        guard let capture, capture.mode == .wholeText, capture.source == .pasteboard else { return }
        TextTarget.collapseSelection(pid: capture.appPid, element: capture.element)
    }

    /// True when the pasteboard holds something new that is not the text of the capture.
    ///
    /// The change count alone does not tell: a host that answers a copy late moves it too, and
    /// then the pasteboard holds the captured text again. To read that as a copy by the user
    /// would drop the snapshot and leave the user with the text of the field as their clipboard.
    private func userCopiedSince(_ capture: TextCapture) -> Bool {
        guard PasteboardBridge.changeCount != capture.pasteboardCount else { return false }
        guard capture.source == .pasteboard else { return true }
        return PasteboardBridge.text(maxUTF16: capture.text.utf16.count + 1) != capture.text
    }

    // ---- shared ----

    private func showIndicator(config: AppConfig, caretRect: CGRect?, working: Bool) {
        switch config.indicatorValue {
        case .animation:
            ProgressPill.shared.show(near: caretRect, working: working)
        case .menubar:
            statusItem?.setWorking(true)
        case .none:
            break
        }
        indicatorShown = true
        // The tooltip is the only place the agent can say that a second press cancels, which is
        // otherwise completely undiscoverable.
        statusItem?.setTooltip(working
            ? "TextFix - fixing text… (press the hotkey again to cancel)"
            : "TextFix - reading text…")
    }

    private func hideIndicator() {
        guard indicatorShown else { return }
        indicatorShown = false
        ProgressPill.shared.hide()
        statusItem?.setWorking(false)
        statusItem?.setTooltip(StatusItem.idleTooltip)
    }

    private func notify(_ title: String, _ message: String, isError: Bool) {
        if isError { Log.warn("\(title): \(message)") } else { Log.info("\(title): \(message)") }
        guard config().notifyOnError else { return }
        Toast.shared.show(title: title, message: message, isError: isError)
    }

    func shutdown() {
        // A request still in flight is cancelled through the usual path, which puts back the
        // pasteboard its capture borrowed.
        cancel()
        currentTask?.cancel()
        currentTask = nil
        // Settled rather than discarded: a quit inside the restore delay would otherwise leave the
        // user holding our output instead of whatever they had copied.
        flushPendingRestore()
        settleLateCopy()
    }
}

/// Main-thread-confined by construction - see the type comment. The request task captures it only
/// to hop back through the main queue, which is the one thing the compiler cannot verify for
/// itself, so the guarantee is asserted here rather than re-established with a lock.
extension FixService: @unchecked Sendable {}
