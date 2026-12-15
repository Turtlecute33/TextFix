// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "aiclient.h"
#include "desktop.h"
#include <QElapsedTimer>
#include <QSet>
#include <QVariantMap>

class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantMap settings READ settings NOTIFY settingsChanged)
    Q_PROPERTY(QString status READ status NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QString platform READ platform CONSTANT)
public:
    // Progress: a request is active. Done: it ended and there is nothing to tell.
    // Info and Error: it ended with a message.
    enum Notice { Progress, Done, Info, Error };
    // The test endpoint is a local server that plays the provider. With it, nothing goes to
    // the real hosts.
    explicit Backend(Desktop *desktop, const QString &directory = {}, QObject *parent = nullptr,
                     const QUrl &testEndpoint = {});
    ~Backend() override;
    QVariantMap settings() const { return m_config.toVariantMap(); }
    QString status() const { return m_status; }
    QString platform() const { return m_desktop->name(); }
    bool busy() const { return m_busy; }
    Q_INVOKABLE bool save(const QVariantMap &values, const QString &key, bool autostart);
    Q_INVOKABLE bool autostart() const;
    Q_INVOKABLE void cancel();
    // Reads config.json again, so that the Settings window shows what the file has now.
    Q_INVOKABLE void reload();
    Q_INVOKABLE QVariantList models(const QString &provider) const;
    Q_INVOKABLE QString defaultPrompt(int action) const;
    void retranslate();
    // True when this desktop has a place for the progress pill (see pill.h).
    void setAnimationAvailable(bool available) { m_animation = available; }
    void start(int action, bool clipboardOnly = false);
    void flushRestore();
    // A shortcut in this time after a paste is not a new fix.
    static constexpr int pasteSettleMs = 300;
signals:
    void changed();
    void settingsChanged();
    // Each event of a request. Not filtered by the settings.
    void notice(const QString &message, int kind);
    // What the desktop shows, after the indicator and notifyOnError settings.
    void notify(const QString &message, int timeout);
    void clearNotification();
    // The progress pill: quiet while the text is read, working once the request is out.
    void pillShown(bool working);
    void pillHidden();
private:
    void probe(bool whole);
    void captured(const QString &text);
    void completed(const QString &answer, const QString &error);
    void fail(const QString &message, Notice kind = Error);
    void announce(const QString &message, Notice kind);
    void restoreCapture();
    void settleLateCopy();
    bool setMarker();
    bool confirmWhole(const QString &text);
    int copyWaitMs() const;
    void collapseSelection();
    void setStatus(const QString &message);
    bool animate() const;
    Desktop *m_desktop;
    QString m_directory, m_status, m_loadError, m_readyStatus;
    QJsonObject m_config, m_action;
    AiClient m_ai;
    QTimer m_probe, m_restore, m_lateGuard;
    QElapsedTimer m_copyWait, m_sincePaste;
    Focus m_focus;
    ClipboardData m_saved, m_pending, m_late;
    QString m_marker, m_clipboardToken, m_input, m_prompt, m_key, m_candidate, m_lateText, m_pastedOver;
    QSet<QString> m_zdrWarned;
    bool m_animation = false;
    bool m_busy = false, m_clipboardOnly = false, m_whole = false, m_loadWarned = false;
    // True from the first copy that TextFix sends until the text of the capture is known.
    bool m_capturing = false, m_lateKnown = false;
    int m_confirmations = 0;
    quint64 m_generation = 0;
};
