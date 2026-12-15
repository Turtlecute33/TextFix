// SPDX-License-Identifier: GPL-3.0-only
#include "backend.h"
#include "config.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>

Backend::Backend(Desktop *desktop, const QString &directory, QObject *parent, const QUrl &testEndpoint)
    : QObject(parent), m_desktop(desktop), m_directory(directory.isEmpty() ? Config::directory() : directory),
      m_ai(nullptr, testEndpoint) {
    m_config = Config::load(m_directory, &m_loadError);
    m_readyStatus = tr("Ready");
    m_status = m_loadError.isEmpty() ? m_readyStatus : m_loadError;
    m_probe.setInterval(60);
    m_restore.setSingleShot(true);
    m_lateGuard.setSingleShot(true);
    connect(&m_lateGuard, &QTimer::timeout, this, &Backend::settleLateCopy);
    connect(&m_probe, &QTimer::timeout, this, [this] { probe(m_whole); });
    connect(&m_restore, &QTimer::timeout, this, &Backend::flushRestore);
    connect(&m_ai, &AiClient::finished, this, &Backend::completed);
}

Backend::~Backend() { cancel(); flushRestore(); settleLateCopy(); }

void Backend::retranslate() {
    const QString ready = tr("Ready");
    if (m_status == m_readyStatus) setStatus(ready);
    m_readyStatus = ready;
}

void Backend::setStatus(const QString &message) { m_status = message; emit changed(); }

bool Backend::autostart() const {
    return QFile::exists(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/autostart/textfix.desktop");
}

QVariantList Backend::models(const QString &provider) const { return Config::models(provider); }

QString Backend::defaultPrompt(int action) const { return action == 1 ? Config::rewritePrompt() : Config::fixPrompt(); }

// Where the desktop has no place for the pill (GNOME on Wayland), "animation" shows the
// notification instead.
bool Backend::animate() const { return m_animation && m_config.value("indicator").toString() == "animation"; }

void Backend::announce(const QString &message, Notice kind) {
    emit notice(message, kind);
    if (kind != Progress) emit pillHidden();
    switch (kind) {
    case Progress:
        if (animate()) emit pillShown(false);
        // The notification stays for the time of the request, then the result replaces it.
        else if (m_config.value("indicator").toString() != "none")
            emit notify(message, qBound(5000, m_config.value("requestBudgetMs").toInt(90000), 300000) + 2000);
        break;
    case Done: emit clearNotification(); break;
    case Info: emit notify(message, 5000); break;
    case Error:
        if (m_config.value("notifyOnError").toBool(true)) emit notify(message, 8000);
        else emit clearNotification();
        break;
    }
}

bool Backend::save(const QVariantMap &values, const QString &key, bool startAtLogin) {
    if (m_busy) { setStatus(tr("Cancel the current request before saving.")); return false; }
    auto next = QJsonObject::fromVariantMap(values);
    const auto provider = next.value("provider").toString();
    if (provider != "openrouter" && provider != "payperq") { setStatus(tr("Choose a supported provider.")); return false; }
    if (next.value("model").toString() == "custom") {
        const QString custom = next.value("customModel").toString().trimmed();
        if (custom.isEmpty()) { setStatus(tr("Enter a custom model slug, or pick one from the list.")); return false; }
        if (!Config::validModelSlug(custom)) {
            setStatus(tr("That does not look like a model slug. Use author/model, for example openai/gpt-4o-mini.")); return false;
        }
        next.insert("customModel", custom);
    } else if (next.value("model").toString().trimmed().isEmpty()) {
        next.insert("model", Config::defaultModel());
    }
    QString error;
    Config::load(m_directory, &error);
    if (!error.isEmpty()) {
        // The file that TextFix could not read is the work of the user. Keep it adjacent to
        // the new file, as the other agents do. Do not write over it.
        const QString path = m_directory + "/config.json";
        // The copy is made first. An old config.json.bad goes away only when the new one exists.
        QFile::remove(path + ".bad.new");
        if (!QFile::copy(path, path + ".bad.new")
            || (QFile::exists(path + ".bad") && !QFile::remove(path + ".bad"))
            || !QFile::rename(path + ".bad.new", path + ".bad")) {
            QFile::remove(path + ".bad.new");
            setStatus(tr("Could not keep the old config.json as config.json.bad. Nothing was saved.")); return false;
        }
        error.clear();
    }
    if (!key.trimmed().isEmpty() && !Config::storeSecret(provider, key.trimmed(), &error)) { setStatus(error); return false; }
    if (!Config::save(m_directory, next, &error)) { setStatus(error); return false; }
    const QString autostartDirectory = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/autostart";
    const QString path = autostartDirectory + "/textfix.desktop";
    if (startAtLogin) {
        QDir().mkpath(autostartDirectory);
        QSaveFile file(path);
        QString executable = QCoreApplication::applicationFilePath();
        // Two levels, as the Desktop Entry specification says: first the characters of a quoted
        // argument, then each backslash again for the string value of the key.
        executable.replace('\\', "\\\\").replace('"', "\\\"").replace('`', "\\`").replace('$', "\\$").replace('%', "%%");
        executable.replace('\\', "\\\\");
        const QByteArray entry = QString("[Desktop Entry]\nType=Application\nName=TextFix\nExec=\"%1\" --background\nIcon=textfix\nTerminal=false\n").arg(executable).toUtf8();
        if (!file.open(QIODevice::WriteOnly) || file.write(entry) != entry.size() || !file.commit()) {
            setStatus(tr("Settings saved, but the login entry could not be written.")); return false;
        }
    } else if (QFile::exists(path) && !QFile::remove(path)) {
        setStatus(tr("Settings saved, but the login entry could not be removed.")); return false;
    }
    m_config = next;
    m_loadError.clear();
    emit settingsChanged();
    setStatus(tr("Saved"));
    return true;
}

void Backend::reload() {
    if (m_busy) return;
    QString error;
    m_config = Config::load(m_directory, &error);
    if (error != m_loadError) {
        m_loadWarned = false;
        // The window shows the status. It must not keep the error of a file that is correct now.
        setStatus(error.isEmpty() ? m_readyStatus : error);
    }
    m_loadError = error;
    emit settingsChanged();
}

void Backend::start(int action, bool clipboardOnly) {
    if (m_busy) { cancel(); return; }
    // The paste of the last fix is still in progress: the target reads the clipboard in this
    // time. A press now is most often a cancel that came late. A new capture here would restore
    // the clipboard early and send Ctrl+C into an application that is still pasting.
    if (m_sincePaste.isValid() && m_sincePaste.elapsed() < pasteSettleMs) return;
    flushRestore();
    settleLateCopy();
    QString error;
    // A config.json with an error does not stop the fix. This request uses the default
    // settings, as on Windows and macOS, and the user gets the message after it.
    m_config = Config::load(m_directory, &error);
    if (error != m_loadError) m_loadWarned = false;
    m_loadError = error;
    error = m_desktop->check(clipboardOnly);
    if (!error.isEmpty()) { fail(error); return; }
    if (action < 0 || action > 1) { fail(tr("Unknown action.")); return; }
    m_action = m_config.value("actions").toArray().at(action).toObject();
    if (!m_action.value("enabled").toBool()) { fail(tr("This action is disabled in config.json.")); return; }
    m_clipboardOnly = clipboardOnly;
    // Read the focus before the key: a keyring that asks for its password takes the focus.
    Focus focus;
    if (!clipboardOnly) {
        focus = m_desktop->focus();
        if (focus.id.isEmpty()) { fail(tr("No focused window. Nothing was changed.")); return; }
        if (Desktop::isOwnWindow(focus)) { fail(tr("Switch to the application that has your text first.")); return; }
        if (Desktop::isTerminal(focus)) {
            fail(tr("TextFix does not work in terminal windows. Copy the text, then run textfix clipboard.")); return;
        }
    }
    m_key.clear();
    if (!m_config.value("dryRun").toBool()) {
        const QString provider = m_config.value("provider").toString();
        if (provider != "openrouter" && provider != "payperq") { fail(tr("Choose a supported provider.")); return; }
        // Before the keyring and the clipboard: with no model the request cannot go out.
        auto modelConfig = m_config;
        if (!m_action.value("model").toString().trimmed().isEmpty()) modelConfig.insert("model", m_action.value("model"));
        if (AiText::resolveModel(modelConfig).isEmpty()) { fail(tr("Choose a model in Settings.")); return; }
        m_key = Config::secret(provider, &error);
        if (m_key.isEmpty()) { fail(error.isEmpty() ? tr("Add your API key in Settings.") : error); return; }
        // The request is sure from here. The handshake runs while the clipboard is read.
        m_ai.prewarm(provider);
    }
    ++m_generation;
    m_busy = true;
    m_saved = {};
    m_clipboardToken.clear();
    setStatus(tr("Fixing text… Press the shortcut again to cancel."));
    // Shown before the text is read, so the user knows that the key was received.
    announce(m_status, Progress);
    if (clipboardOnly) {
        bool ok;
        const QString text = m_desktop->text(&ok);
        if (!ok) { fail(tr("Could not read clipboard text.")); return; }
        m_clipboardToken = text;
        captured(text);
        return;
    }
    m_focus = focus;
    m_saved = m_desktop->snapshot();
    if (!m_saved.valid) { fail(tr("Could not preserve the clipboard. Copy some text first, then try again.")); return; }
    // The token is set before the write: a helper that reports an error can still have put
    // the marker on the clipboard, and the cleanup must know the marker as its own.
    m_whole = false;
    m_confirmations = 0;
    // Started before the first exit that restores: the cleanup reads this timer.
    m_copyWait.start();
    if (!setMarker()) { fail(tr("Could not write to the clipboard.")); return; }
    // From here the answer to a copy that TextFix sent can arrive at any time.
    m_capturing = true;
    if (!m_desktop->shortcut(m_focus, "C")) { fail(tr("Could not copy from the focused window.")); return; }
    // Many hosts complete the copy before the helper returns. Record it immediately so
    // cancellation before the first polling tick can still restore the borrowed clipboard.
    bool copied;
    const QString immediate = m_desktop->text(&copied);
    if (copied && immediate != m_marker) m_clipboardToken = immediate;
    m_copyWait.restart();
    m_probe.start();
}

// A value that nothing else puts on the clipboard. While the clipboard has it, the copy that
// TextFix sent has no answer.
bool Backend::setMarker() {
    m_marker = "textfix-probe-" + QUuid::createUuid().toString();
    m_clipboardToken = m_marker;
    return m_desktop->setText(m_marker);
}

// After Select All, an application that was slow can still answer the first copy, with only
// the selection. The field is fully selected then, so the fix of that text would replace all
// of it. The text is used only when one more copy gives the same text.
bool Backend::confirmWhole(const QString &text) {
    if (m_confirmations > 0 && text == m_candidate) return true;
    if (m_confirmations == 2) {
        fail(tr("The application answers the copy too slowly. Nothing was changed. Try again."));
        return false;
    }
    ++m_confirmations;
    m_candidate = text;
    if (!setMarker() || !m_desktop->shortcut(m_focus, "C")) { fail(tr("Could not select and copy this field.")); return false; }
    m_copyWait.restart();
    return false;
}

void Backend::probe(bool whole) {
    if (!m_busy) return;
    if (m_desktop->focus().id != m_focus.id) { fail(tr("Focus changed while reading. Nothing was replaced.")); return; }
    bool ok;
    const QString text = m_desktop->text(&ok);
    if (ok && text != m_marker) {
        m_clipboardToken = text;
        if (whole && !text.trimmed().isEmpty() && !confirmWhole(text)) return;
        m_probe.stop();
        captured(text);
        return;
    }
    if (m_copyWait.elapsed() < copyWaitMs()) return;
    // The copy that confirms the text got no answer. The text that came first is the answer.
    if (whole && m_confirmations > 0) { m_probe.stop(); captured(QString(m_candidate)); return; }
    // A read that fails is not "nothing selected". Select All here could replace a document
    // in which the user selected a picture.
    if (!ok) { fail(tr("Could not read clipboard text.")); return; }
    if (whole || !m_action.value("wholeTextWhenNoSelection").toBool(true)) {
        fail(tr("No selected text. Select editable text and try again.")); return;
    }
    if (!m_desktop->shortcut(m_focus, "A")) { fail(tr("Could not select and copy this field.")); return; }
    // Set before the copy: if the copy fails, the cleanup must still deselect the field.
    m_whole = true;
    if (!m_desktop->shortcut(m_focus, "C")) { fail(tr("Could not select and copy this field.")); return; }
    m_copyWait.restart();
}

int Backend::copyWaitMs() const {
    return qBound(100, m_config.value(m_whole ? "copyTimeoutMs" : "selectionProbeMs").toInt(m_whole ? 900 : 400), 5000);
}

void Backend::captured(const QString &text) {
    m_capturing = false;
    m_candidate.clear();
    const int limit = qBound(100, m_config.value("maxInputLength").toInt(10000), 100000);
    if (text.trimmed().isEmpty()) { fail(tr("There is no text to fix.")); return; }
    if (text.size() > limit) {
        fail(tr("The text is longer than %1 characters. Nothing was sent. Select a smaller part.").arg(limit)); return;
    }
    m_input = text;
    m_prompt = m_action.value("prompt").toString();
    if (m_prompt.trimmed().isEmpty()) m_prompt = Config::fixPrompt();
    setStatus(tr("Waiting for the answer… Press the shortcut again to cancel."));
    if (animate()) emit pillShown(true);
    if (m_config.value("dryRun").toBool()) {
        const quint64 generation = m_generation;
        QTimer::singleShot(0, this, [this, generation] { if (m_busy && m_generation == generation) completed(m_input.toUpper(), {}); });
        return;
    }
    auto requestConfig = m_config;
    const QString overrideModel = m_action.value("model").toString().trimmed();
    if (!overrideModel.isEmpty()) requestConfig.insert("model", overrideModel);
    if (AiText::resolveModel(requestConfig).isEmpty()) { fail(tr("Choose a model in Settings.")); return; }
    m_ai.start(text, m_prompt, requestConfig, m_key);
    m_key.clear();
}

void Backend::completed(const QString &answer, const QString &error) {
    if (!m_busy) return;
    if (!error.isEmpty()) { fail(error); return; }
    QString cleanError;
    const QString output = AiText::clean(answer, m_input, m_prompt, &cleanError);
    if (!cleanError.isEmpty()) { fail(cleanError); return; }
    if (output == m_input) { fail(tr("No changes needed. The text is already fine."), Info); return; }
    if (!m_clipboardOnly && m_desktop->focus().id != m_focus.id) {
        // Keep both the original clipboard and the new text safe. A focus change should never
        // overwrite a clipboard the user copied while the request was in flight.
        fail(tr("Focus changed during the request. Nothing was replaced; try again in the original field.")); return;
    }
    // Read after the focus check, which takes time: a copy by the user in that time must be seen.
    bool ok;
    const auto currentText = m_desktop->text(&ok);
    if (m_clipboardOnly && (!ok || currentText != m_clipboardToken)) {
        fail(tr("The clipboard changed during the request. Nothing was overwritten.")); return;
    }
    ClipboardData restoreTo = m_saved;
    // Only a read that worked shows a copy by the user. After a read that failed, the snapshot
    // of the capture is still the best copy of what the user had.
    // The text of the capture is not one either: the application answered a copy late.
    if (!m_clipboardOnly && ok && currentText != m_clipboardToken && currentText != m_input) {
        restoreTo = m_desktop->snapshot();
        if (!restoreTo.valid) { fail(tr("The clipboard changed and could not be preserved. Nothing was replaced.")); return; }
    }
    if (!m_desktop->setText(output)) { fail(tr("Could not write the result to the clipboard.")); return; }
    m_clipboardToken = output;
    if (!m_clipboardOnly && !m_desktop->shortcut(m_focus, "V")) {
        m_saved = restoreTo;
        fail(tr("Could not paste into the original window. Nothing was replaced.")); return;
    }
    m_busy = false;
    m_whole = false;
    if (!m_clipboardOnly) m_sincePaste.start();
    if (!m_clipboardOnly && m_config.value("restoreClipboard").toBool(true)) {
        m_pending = restoreTo;
        m_pastedOver = m_input;
        m_restore.start(qBound(100, m_config.value("clipboardRestoreDelayMs").toInt(300), 5000));
    }
    m_input.clear();
    m_saved = {};
    setStatus(m_clipboardOnly ? tr("Fixed text is on the clipboard. Paste it when ready.") : tr("Text replaced. Undo in the original app to restore it."));
    // In direct mode the changed text is the feedback, so the progress notification only closes.
    announce(m_status, m_clipboardOnly ? Info : Done);
    const QString model = m_action.value("model").toString().trimmed().isEmpty()
        ? AiText::resolveModel(m_config) : m_action.value("model").toString().trimmed();
    // There is one notification, and a new one replaces the one before it. The notice that
    // was not shown stays for the next fix.
    if (!m_loadError.isEmpty() && !m_loadWarned) {
        m_loadWarned = true;
        announce(m_loadError, Error);
    } else if (m_ai.fellBackFromZdr() && !m_config.value("dryRun").toBool() && !m_zdrWarned.contains(model)) {
        m_zdrWarned.insert(model);
        announce(tr("No zero-retention route for %1. TextFix used a provider that does not keep your text for training.").arg(model), Info);
    }
}

// Select All left the whole field selected and nothing was pasted over it. With the text still
// selected, the next key that the user types would replace all of it.
void Backend::collapseSelection() {
    if (m_whole && !m_clipboardOnly) m_desktop->shortcut(m_focus, "Right");
    m_whole = false;
}

void Backend::restoreCapture() {
    const bool capturing = m_capturing;
    m_capturing = false;
    m_candidate.clear();
    if (!m_saved.valid || m_clipboardOnly) return;
    bool ok;
    const QString now = m_desktop->text(&ok);
    // During the capture the clipboard has the marker or the answer to a copy that TextFix
    // sent, also when the read fails or the answer was not seen yet. After the capture, a
    // clipboard that changed has a copy by the user, and that copy stays.
    // The text of the capture is a late answer to a copy of TextFix, not a copy by the user.
    if (capturing || (ok && (now == m_clipboardToken || (!m_input.isEmpty() && now == m_input)))) {
        const bool written = m_desktop->write(m_saved);
        // The application can still answer the copy after this restore, and a helper that
        // failed can work a moment later. Keep the snapshot for the time that the copy had.
        if (capturing || !written) {
            m_late = m_saved;
            m_lateText = written ? m_desktop->text(&ok) : QString();
            m_lateKnown = written && ok;
            if (!written || ok) m_lateGuard.start(int(qBound(qint64(100), copyWaitMs() - m_copyWait.elapsed(), qint64(5000))));
            else m_late = {};
        }
    }
    m_saved = {};
}

// Runs when the time for a copy that was stopped early is over. If the clipboard changed after
// the restore, the late answer of the application is there, and the snapshot goes back again.
void Backend::settleLateCopy() {
    m_lateGuard.stop();
    if (!m_late.valid) return;
    bool ok = false;
    const bool changed = !m_lateKnown || (m_desktop->text(&ok) != m_lateText && ok);
    if (changed && !m_desktop->write(m_late)) announce(tr("The clipboard could not be restored."), Error);
    m_late = {};
    m_lateText.clear();
}

void Backend::flushRestore() {
    m_restore.stop();
    if (!m_pending.valid) return;
    bool ok;
    const QString now = m_desktop->text(&ok);
    // The text of the capture is an answer to the copy of TextFix that came after the paste.
    // It is not a copy by the user.
    if (ok && (now == m_clipboardToken || (!m_pastedOver.isEmpty() && now == m_pastedOver)) && !m_desktop->write(m_pending))
        announce(tr("The clipboard could not be restored."), Error);
    m_pending = {};
    m_pastedOver.clear();
}

void Backend::cancel() {
    ++m_generation;
    m_ai.cancel();
    m_probe.stop();
    m_key.clear();
    if (m_busy) {
        // The restore comes first: it needs to know that the copy was the one of the whole field.
        restoreCapture();
        collapseSelection();
        m_busy = false;
        m_input.clear();
        setStatus(tr("Cancelled"));
        announce(m_status, Done);
    }
    // A restore that waits on its timer stays there. The application can still read the fixed
    // text for its paste, and a cancel with no request must not give it the old clipboard.
}

void Backend::fail(const QString &message, Notice kind) {
    m_probe.stop();
    m_ai.cancel();
    restoreCapture();
    if (m_busy) collapseSelection();
    m_key.clear();
    m_input.clear();
    m_busy = false;
    setStatus(message);
    announce(message, kind);
}
