// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// The resident half of the app: it owns the menu bar item, the global hotkeys and the settings
/// window, and does nothing whatsoever until a hotkey is pressed.
///
/// There is no window at launch, no Dock icon and no main menu on screen - the activation policy is
/// `.accessory`. The menu that *is* built below exists only so the standard editing shortcuts work
/// inside the settings window; without a main menu, Cmd+V in a text field does nothing, which is a
/// memorable way to discover how much AppKit routes through the menu bar.
final class AppDelegate: NSObject, NSApplicationDelegate {
    static let showSettingsNotification = Notification.Name("com.turtlecute33.textfix.showSettings")

    private var config = AppConfig()
    private var statusItem: StatusItem?
    private var fixService: FixService?
    private let hotkeys = HotkeyManager()
    private var settings: SettingsWindowController?
    private var paused = false
    /// True while a hotkey field of the settings window records. The hotkeys stay released then.
    private var recording = false

    func applicationDidFinishLaunching(_ notification: Notification) {
        config = AppConfig.load()
        Log.verbose = config.verboseLog

        buildMainMenu()

        let statusItem = StatusItem(config: config)
        self.statusItem = statusItem
        wireStatusItem(statusItem)

        fixService = FixService(config: { [weak self] in self?.config ?? AppConfig() }, statusItem: statusItem)

        hotkeys.install { [weak self] index in
            self?.onHotkey(index)
        }

        // A second launch - from Spotlight, from the Finder - brings up the settings of the copy
        // that is already running instead of fighting it for the hotkeys.
        //
        // Any process running as this user can post this notification and make the settings window
        // appear. That is not worth defending against: every same-user IPC channel has the identical
        // exposure, and code already running as the user can simply quit the agent instead. The
        // notification carries nothing and does nothing but open a window.
        DistributedNotificationCenter.default().addObserver(
            self,
            selector: #selector(openSettings),
            name: AppDelegate.showSettingsNotification,
            object: nil)

        applyConfig()
        Log.info("Agent started")

        if config.loadFailed {
            Toast.shared.show(
                title: "Settings not read",
                message: "config.json could not be read, so TextFix uses its defaults. The log has the details.",
                isError: true)
        }

        if config.wasCreatedFresh {
            // First run: an agent with no API key can do nothing, so say so up front rather than
            // waiting for the user to press a hotkey and get an error.
            openSettings()
            if !Permissions.isTrusted { Permissions.requestWithSystemPrompt() }
        } else if config.prewarmOnStartup, !config.dryRun, !config.loadFailed,
                  SecretStore.hasApiKey(for: config.providerValue) {
            // Not after a config.json that could not be read: the defaults would bring this back
            // for a user who turned it off.
            // Warms the TLS session so the first fix of the session is as fast as the second.
            // Opt-out, because it is the one thing the agent does without being asked.
            AiClient.prewarm(config.providerValue)
        }
    }

    func applicationWillTerminate(_ notification: Notification) {
        hotkeys.uninstall()
        fixService?.shutdown()
        ProgressPill.shared.shutdown()
        Toast.shared.shutdown()
        statusItem?.shutdown()
        DistributedNotificationCenter.default().removeObserver(self)
        Log.info("Agent stopped")
        Log.flush()
    }

    /// Nothing can close the agent by accident: the settings window closing is not the app quitting.
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { false }

    // ---- wiring ----

    private func wireStatusItem(_ statusItem: StatusItem) {
        statusItem.onSettings = { [weak self] in self?.openSettings() }
        statusItem.onTogglePause = { [weak self] in self?.togglePause() }
        statusItem.onOpenConfigFolder = {
            NSWorkspace.shared.open(AppConfig.directory)
        }
        statusItem.onOpenLog = {
            let manager = FileManager.default
            if manager.fileExists(atPath: Log.fileURL.path) {
                NSWorkspace.shared.open(Log.fileURL)
            } else {
                NSWorkspace.shared.open(Log.directory)
            }
        }
        statusItem.onQuit = { NSApp.terminate(nil) }
        statusItem.onActionHint = { [weak self] index in
            guard let self, index < self.config.actions.count else { return }
            let action = self.config.actions[index]
            let binding = HotkeyBinding.parse(action.hotkey)
            let hint = (binding?.isEmpty ?? true)
                ? "Assign a hotkey for \(action.name) in settings."
                : "Press \(binding!.display()) while your text box has focus."
            Toast.shared.show(title: action.name, message: hint, isError: false)
        }
    }

    private func onHotkey(_ index: Int) {
        fixService?.start(actionIndex: index)
    }

    private func togglePause() {
        paused.toggle()
        applyConfig()
    }

    private func applyConfig() {
        Log.verbose = config.verboseLog
        Keystrokes.keyEventDelayMs = config.keyEventDelayMs
        registerHotkeys()
        statusItem?.update(config: config, paused: paused)
    }

    private func registerHotkeys() {
        hotkeys.unregisterAll()
        // Not while a hotkey field records: "Pause hotkeys" turned off in the menu must not give
        // the hotkeys back before the field has the combination.
        guard !paused, !recording else { return }

        var bindings: [(index: Int, binding: HotkeyBinding)] = []
        for (index, action) in config.actions.enumerated() where action.enabled {
            guard let binding = HotkeyBinding.parse(action.hotkey), !binding.isEmpty else {
                if !action.hotkey.trimmingCharacters(in: .whitespaces).isEmpty {
                    Log.warn("Could not understand the hotkey for \(action.name): \(action.hotkey)")
                }
                continue
            }
            if let refusal = binding.refusal {
                Log.warn("Hotkey for \(action.name) not registered: \(refusal)")
                Toast.shared.show(
                    title: "Hotkey not used",
                    message: "\(action.name) (\(binding.display())): \(refusal). Set a different hotkey in TextFix settings.",
                    isError: true)
                continue
            }
            bindings.append((index, binding))
        }

        let failed = hotkeys.register(bindings)
        if !failed.isEmpty {
            let names = failed.compactMap { index -> String? in
                guard index < config.actions.count else { return nil }
                let action = config.actions[index]
                let binding = HotkeyBinding.parse(action.hotkey)
                return "\(action.name) (\(binding?.display() ?? action.hotkey))"
            }
            Toast.shared.show(
                title: "Hotkey unavailable",
                message: "Another app already owns: \(names.joined(separator: ", "))",
                isError: true)
        }
    }

    // ---- settings ----

    @objc func openSettings() {
        if let settings, settings.isOpen {
            settings.show()
            return
        }
        // A registered hotkey never reaches a window, so the recorder could not capture the
        // combination the user is already using. They are released while a hotkey field is
        // recording, and only then: a settings window left open behind other apps must not leave
        // the hotkeys dead with nothing to say why.
        settings = SettingsWindowController(config: config, onRecording: { [weak self] recording in
            guard let self else { return }
            self.recording = recording
            self.registerHotkeys()
        }) { [weak self] saved in
            guard let self else { return }
            self.settings = nil
            self.recording = false
            if let saved {
                saved.normalize()
                self.config = saved
                if self.config.save() {
                    Log.info("Settings saved")
                } else {
                    Toast.shared.show(
                        title: "Settings not saved",
                        message: "config.json could not be written. The new settings stay until TextFix quits. The log has the details.",
                        isError: true)
                }
            }
            self.applyConfig()
        }
        settings?.show()
    }

    // ---- main menu ----

    /// The minimum menu an accessory app needs: an app menu so Cmd+Q works from anywhere, and an
    /// Edit menu so the text fields in the settings window get undo, cut, copy, paste and select
    /// all. AppKit routes all of those through the menu bar, so without this they simply do not
    /// work - and none of it is ever visible, because the app never activates as a foreground app
    /// with its own menu bar except while the settings window is open.
    private func buildMainMenu() {
        let mainMenu = NSMenu()

        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        appMenu.addItem(withTitle: "Settings…", action: #selector(openSettings), keyEquivalent: ",")
            .target = self
        appMenu.addItem(.separator())
        appMenu.addItem(
            withTitle: "Hide TextFix", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        appMenu.addItem(.separator())
        appMenu.addItem(
            withTitle: "Quit TextFix", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenuItem.submenu = appMenu
        mainMenu.addItem(appMenuItem)

        let editMenuItem = NSMenuItem()
        let editMenu = NSMenu(title: "Edit")
        editMenu.addItem(withTitle: "Undo", action: Selector(("undo:")), keyEquivalent: "z")
        editMenu.addItem(withTitle: "Redo", action: Selector(("redo:")), keyEquivalent: "Z")
        editMenu.addItem(.separator())
        editMenu.addItem(withTitle: "Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x")
        editMenu.addItem(withTitle: "Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: "Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v")
        editMenu.addItem(
            withTitle: "Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editMenuItem.submenu = editMenu
        mainMenu.addItem(editMenuItem)

        // Cmd+W closes the settings window, as in each Mac app.
        let windowMenuItem = NSMenuItem()
        let windowMenu = NSMenu(title: "Window")
        windowMenu.addItem(withTitle: "Close", action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        windowMenuItem.submenu = windowMenu
        mainMenu.addItem(windowMenuItem)

        NSApp.mainMenu = mainMenu
    }
}
