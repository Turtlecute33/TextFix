// SPDX-License-Identifier: GPL-3.0-only
#include "desktop.h"
#include <QClipboard>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

ToolResult runTool(const QString &program, const QStringList &arguments, const QByteArray &input, int timeout) {
    QProcess process;
    process.start(program, arguments);
    if (!process.waitForStarted(timeout)) return {};
    if (!input.isEmpty()) process.write(input);
    process.closeWriteChannel();
    QElapsedTimer elapsed;
    elapsed.start();
    QByteArray output, diagnostic;
    while (process.state() != QProcess::NotRunning) {
        process.waitForFinished(qMin(50, timeout));
        output += process.readAllStandardOutput();
        diagnostic += process.readAllStandardError();
        // Clipboard owners and helpers are external processes. Never wait indefinitely or
        // allocate an unbounded clipboard image just to restore it after a tiny text edit.
        if (elapsed.elapsed() > timeout || output.size() > 16 * 1024 * 1024 || diagnostic.size() > 65536) {
            process.kill();
            process.waitForFinished(500);
            return {};
        }
    }
    output += process.readAllStandardOutput();
    diagnostic += process.readAllStandardError();
    return {process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0, output, diagnostic};
}

bool Desktop::setText(const QString &text) {
    return write({{{"text/plain;charset=utf-8", text.toUtf8()}}, true});
}

// A terminal shows its scrollback as one field, and a paste into a shell or an editor in
// command mode can run what the model wrote. The other agents refuse terminals for this reason.
bool Desktop::isTerminal(const Focus &focus) {
    static const QRegularExpression pattern(
        "\\b(kitty|alacritty|ghostty|foot|footclient|wezterm|gnome-terminal|org\\.gnome\\.Terminal|ptyxis|kgx|org\\.gnome\\.Console|konsole"
        "|xterm|urxvt|rxvt|putty|mlterm|zutty|tilix|terminator|xfce4-terminal|lxterminal|qterminal|terminology|blackbox"
        "|mate-terminal|deepin-terminal|io\\.elementary\\.terminal|com\\.system76\\.CosmicTerm|cosmic-term|st"
        "|rio|warp|tabby|hyper|sakura|guake|yakuake|tilda|contour|cool-retro-term|termite|termius)\\b"
        "|\\borg\\.omarchy\\.|\\bTUI\\.",
        QRegularExpression::CaseInsensitiveOption);
    return focus.terminal || pattern.match(focus.app).hasMatch();
}

// The Settings window of TextFix. A fix there would send a prompt or a model slug to the
// provider and paste the answer into the window.
bool Desktop::isOwnWindow(const Focus &focus) {
    static const QRegularExpression pattern("\\btextfix\\b", QRegularExpression::CaseInsensitiveOption);
    return pattern.match(focus.app).hasMatch();
}
LinuxDesktop::LinuxDesktop()
    : m_wayland(!qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") || qEnvironmentVariable("XDG_SESSION_TYPE") == "wayland"),
      m_hyprland(m_wayland && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE")) {
    if (m_hyprland) m_lua = runTool("hyprctl", {"--help"}).output.contains("eval");
}

QString LinuxDesktop::name() const {
    return m_hyprland ? "Hyprland" : m_wayland ? "Wayland (clipboard mode)" : "X11";
}

QString LinuxDesktop::check(bool clipboardOnly) const {
    const QStringList tools = m_wayland ? QStringList{"wl-copy", "wl-paste"} : clipboardOnly ? QStringList{} : QStringList{"xdotool", "xprop"};
    for (const auto &tool : tools)
        if (QStandardPaths::findExecutable(tool).isEmpty()) return QObject::tr("Missing required tool: %1").arg(tool);
    if (m_hyprland && !clipboardOnly && QStandardPaths::findExecutable("hyprctl").isEmpty())
        return QObject::tr("Missing required tool: hyprctl");
    if (m_wayland && !m_hyprland && !clipboardOnly)
        return QObject::tr("This Wayland desktop requires clipboard mode. Copy your text, run textfix clipboard, then paste the result.");
    return {};
}

Focus LinuxDesktop::focus() {
    if (m_hyprland) {
        auto result = runTool("hyprctl", {"-j", "activewindow"});
        if (!result.ok) return {};
        auto object = QJsonDocument::fromJson(result.output).object();
        const QString id = object.value("address").toString();
        if (!QRegularExpression("^0x[0-9a-fA-F]+$").match(id).hasMatch() || id == "0x0") return {};
        // Omarchy tags each terminal window. A dynamic tag has "*" at its end.
        bool terminal = false;
        for (const auto &tag : object.value("tags").toArray())
            if (tag.toString().remove('*') == "terminal") terminal = true;
        return {id, object.value("class").toString(), terminal};
    }
    if (!m_wayland) {
        auto result = runTool("xdotool", {"getwindowfocus"});
        const QString id = QString::fromUtf8(result.output).trimmed();
        if (!result.ok || !QRegularExpression("^[0-9]+$").match(id).hasMatch()) return {};
        const auto app = runTool("xprop", {"-id", id, "WM_CLASS"});
        if (!app.ok) return {};
        return {id, QString::fromUtf8(app.output)};
    }
    return {};
}

bool LinuxDesktop::shortcut(const Focus &target, const QString &key) {
    // "Right" goes with no modifier: it puts the caret at the end of a selection.
    const bool plain = key == "Right";
    // Hyprland sends a key to the window with this address, so "Right" also gets to a window
    // that lost the focus. The field there must not stay fully selected. Each other key
    // needs the focus: it reads or changes the text.
    if (target.id.isEmpty() || (!(m_hyprland && plain) && focus().id != target.id)) return false;
    const QString mods = plain ? "" : "CTRL";
    if (m_hyprland) {
        // IDs and keys are validated; no input text or secrets ever become shell/Lua code.
        if (!QStringList{"A", "C", "V", "Right"}.contains(key)) return false;
        const auto result = m_lua
            ? runTool("hyprctl", {"eval", "hl.dispatch(hl.dsp.send_shortcut({mods=\"" + mods + "\",key=\"" + key + "\",window=\"address:" + target.id + "\"}))"})
            : runTool("hyprctl", {"dispatch", "sendshortcut", mods + "," + key + ",address:" + target.id});
        const QByteArray lower = result.output.toLower();
        return result.ok && !lower.contains("error") && !lower.contains("unknown") && !lower.contains("invalid");
    }
    return !m_wayland && runTool("xdotool", {"key", "--clearmodifiers", plain ? key : "ctrl+" + key.toLower()}).ok;
}

// True when this process owns the clipboard: the user copied in the Settings window. Only the
// GUI thread can answer a read of that data, and wl-paste would stop this thread while it waits
// for the answer. Qt has the data in memory, so it is read from there.
static bool ownsClipboard() {
    const auto *clipboard = QGuiApplication::clipboard();
    return clipboard && clipboard->ownsClipboard() && clipboard->mimeData();
}

ClipboardData LinuxDesktop::snapshot() {
    ClipboardData saved;
    if (m_wayland && ownsClipboard()) {
        const auto *mime = QGuiApplication::clipboard()->mimeData();
        // One format, as in the wl-paste path below: wl-copy puts back one.
        for (const auto &preferred : {QString("text/plain;charset=utf-8"), QString("text/plain"), QString("image/png")})
            if (mime->hasFormat(preferred)) { saved.formats.insert(preferred, mime->data(preferred)); break; }
        if (saved.formats.isEmpty() && !mime->formats().isEmpty())
            saved.formats.insert(mime->formats().first(), mime->data(mime->formats().first()));
    } else if (m_wayland) {
        const auto types = runTool("wl-paste", {"--list-types"});
        if (!types.ok) {
            // wl-paste exits nonzero both for an empty clipboard and a dead compositor. Only
            // accept the former when its diagnostic explicitly says there is no selection.
            // A separate text read cannot distinguish those cases, so fail without borrowing it.
            if (types.diagnostic.contains("Nothing is copied")) return {{}, true};
            return saved;
        }
        const auto formats = QString::fromUtf8(types.output).split('\n', Qt::SkipEmptyParts);
        if (formats.isEmpty()) return {{}, true};
        QString mime;
        for (const auto &preferred : {QString("text/plain;charset=utf-8"), QString("text/plain"), QString("image/png")})
            if (formats.contains(preferred)) { mime = preferred; break; }
        if (mime.isEmpty()) mime = formats.first();
        const auto data = runTool("wl-paste", {"--no-newline", "--type", mime});
        if (!data.ok) return saved;
        saved.formats.insert(mime, data.output);
    } else {
        const auto *mime = QGuiApplication::clipboard()->mimeData();
        if (mime) for (const auto &format : mime->formats()) saved.formats.insert(format, mime->data(format));
    }
    saved.valid = true;
    return saved;
}

QString LinuxDesktop::text(bool *ok) {
    if (m_wayland && !ownsClipboard()) {
        const auto result = runTool("wl-paste", {"--no-newline", "--type", "text"});
        // A clipboard with a picture or a file and no text. As on X11, it reads as an empty
        // text: the caller must not see it as a clipboard that it could not read.
        *ok = result.ok || result.diagnostic.contains("No suitable type");
        return QString::fromUtf8(result.ok ? result.output : QByteArray());
    }
    *ok = true;
    return QGuiApplication::clipboard()->text();
}

bool LinuxDesktop::write(const ClipboardData &data) {
    if (!data.valid) return false;
    if (m_wayland) {
        if (data.formats.isEmpty()) return runTool("wl-copy", {"--clear"}).ok;
        const auto it = data.formats.constBegin();
        // Sensitive hints are supported by newer wl-clipboard. Older versions still work,
        // with their normal clipboard history behavior, which is documented in the README.
        // Asked again after a call that failed, or one slow start would turn the hint off
        // until the agent starts again.
        static int sensitive = -1;
        if (sensitive < 0) {
            const auto help = runTool("wl-copy", {"--help"});
            if (help.ok || !help.output.isEmpty()) sensitive = help.output.contains("--sensitive");
        }
        QStringList args{"--type", it.key()};
        if (sensitive > 0) args.append("--sensitive");
        return runTool("wl-copy", args, it.value()).ok;
    }
    auto *mime = new QMimeData;
    for (auto it = data.formats.begin(); it != data.formats.end(); ++it) {
        mime->setData(it.key(), it.value());
        // Qt offers the X11 targets UTF8_STRING, STRING and TEXT only for "text/plain". Older
        // toolkits ask for those and would paste nothing.
        if (it.key() == "text/plain;charset=utf-8" && !data.formats.contains("text/plain"))
            mime->setText(QString::fromUtf8(it.value()));
    }
    QGuiApplication::clipboard()->setMimeData(mime);
    return true;
}
