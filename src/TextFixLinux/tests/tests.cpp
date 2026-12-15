// SPDX-License-Identifier: GPL-3.0-only
#include "aiclient.h"
#include "backend.h"
#include "config.h"
#include "pillscene.h"
#include "theme.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlExpression>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QProcess>
#include <QSaveFile>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QtTest>
#include <functional>
#include <vector>

class FakeDesktop : public Desktop {
public:
    QString clipboard = "original clipboard", selection = "rough text", whole = "whole field", pasted;
    Focus active{"window1", "editor"};
    QStringList keys;
    bool available = true;
    // False plays a clipboard that the helper cannot read as text.
    bool readable = true;
    std::function<void()> beforeCopy;
    // When set: what each copy puts on the clipboard, in sequence. An empty entry is a copy
    // that the application has not answered yet.
    QStringList answers;
    QString name() const override { return "Test desktop"; }
    QString check(bool) const override { return {}; }
    Focus focus() override { return active; }
    bool shortcut(const Focus &target, const QString &key) override {
        if (target.id != active.id) return false;
        keys.append(key);
        if (key == "C") {
            if (beforeCopy) beforeCopy();
            if (!answers.isEmpty()) { const QString answer = answers.takeFirst(); if (!answer.isEmpty()) clipboard = answer; }
            else if (!selection.isEmpty()) clipboard = selection;
        }
        if (key == "A") selection = whole;
        if (key == "V") pasted = clipboard;
        return true;
    }
    ClipboardData snapshot() override { return {{{"text/plain", clipboard.toUtf8()}}, available}; }
    QString text(bool *ok) override { *ok = readable; return readable ? clipboard : QString(); }
    bool write(const ClipboardData &data) override {
        if (!data.valid) return false;
        clipboard = data.formats.isEmpty() ? "" : QString::fromUtf8(data.formats.first());
        return true;
    }
};

// A local HTTP server that plays the provider. The script gets the number of the request and
// its JSON body, and returns the status line and the body of the answer.
class FakeProvider : public QObject {
public:
    struct Answer { QByteArray status = "200 OK", body, headers; };
    std::function<Answer(int, const QJsonObject &)> script;
    QList<QJsonObject> requests;
    QTcpServer server;
    FakeProvider() {
        server.listen(QHostAddress::LocalHost);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            auto *socket = server.nextPendingConnection();
            auto *request = new QByteArray;
            connect(socket, &QTcpSocket::readyRead, socket, [this, socket, request] {
                request->append(socket->readAll());
                const int headerEnd = request->indexOf("\r\n\r\n");
                if (headerEnd < 0) return;
                const auto match = QRegularExpression("Content-Length: ([0-9]+)", QRegularExpression::CaseInsensitiveOption).match(QString::fromUtf8(request->left(headerEnd)));
                if (request->size() < headerEnd + 4 + match.captured(1).toInt()) return;
                requests.append(QJsonDocument::fromJson(request->mid(headerEnd + 4)).object());
                const Answer answer = script(requests.size(), requests.last());
                socket->write("HTTP/1.1 " + answer.status + "\r\n" + answer.headers + "Content-Type: application/json\r\nContent-Length: "
                              + QByteArray::number(answer.body.size()) + "\r\nConnection: close\r\n\r\n" + answer.body);
                socket->disconnectFromHost();
            });
            connect(socket, &QTcpSocket::disconnected, socket, [socket, request] { delete request; socket->deleteLater(); });
        });
    }
    QUrl url() const { return QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())); }
    static QByteArray fixed() { return R"({"choices":[{"finish_reason":"stop","message":{"content":"fixed"}}]})"; }
};

class Tests : public QObject {
    Q_OBJECT
    QTemporaryDir m_configHome;
    static void write(const QString &path, const QByteArray &data) {
        QSaveFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(data), data.size());
        QVERIFY(file.commit());
    }
    static void configure(const QString &directory, bool dryRun = true) {
        auto config = Config::defaults();
        config.insert("dryRun", dryRun);
        config.insert("selectionProbeMs", 100);
        QString error;
        QVERIFY(Config::save(directory, config, &error));
    }
private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        // Backend::save writes or removes the login entry in the config location of the user.
        // The tests must not touch the real one.
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
    }
    void init() { AiClient::forgetRouteFacts(); }
    void configMergesActionsAndPreservesUnknownKeys() {
        QTemporaryDir dir;
        write(dir.filePath("config.json"), R"({"model":"mine/model","future":42,"actions":[{"prompt":"my prompt"}]})");
        QString error;
        auto config = Config::load(dir.path(), &error);
        QVERIFY(error.isEmpty());
        QCOMPARE(config.value("future").toInt(), 42);
        QCOMPARE(config.value("actions").toArray().size(), 2);
        QCOMPARE(config.value("actions").toArray()[0].toObject().value("prompt").toString(), "my prompt");
        QVERIFY(config.value("actions").toArray()[1].toObject().value("enabled").toBool());
    }
    void malformedConfigIsKeptAsBad() {
        QTemporaryDir dir;
        write(dir.filePath("config.json"), "{bad json");
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        QVERIFY(backend.save(Config::defaults().toVariantMap(), {}, false));
        QFile kept(dir.filePath("config.json.bad"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), QByteArray("{bad json"));
        QString error;
        Config::load(dir.path(), &error);
        QVERIFY(error.isEmpty());
    }
    void malformedConfigStillFixesWithDefaults() {
        QTemporaryDir dir;
        write(dir.filePath("config.json"), "{bad json");
        qputenv("TEXTFIX_API_KEY", "test-key");
        // The keyring comes first. No session bus, so secret-tool cannot read a real key here.
        const QByteArray bus = qgetenv("DBUS_SESSION_BUS_ADDRESS");
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + dir.filePath("no-dbus").toUtf8());
        FakeDesktop desktop;
        // Dry run is off here, so the backend gets a local endpoint: nothing goes to a real host.
        FakeProvider provider;
        Backend backend(&desktop, dir.path(), nullptr, provider.url());
        QStringList errors;
        connect(&backend, &Backend::notice, this, [&](const QString &message, int kind) { if (kind == Backend::Error) errors.append(message); });
        backend.start(0);
        QVERIFY(backend.busy());
        backend.cancel();
        qunsetenv("TEXTFIX_API_KEY");
        if (bus.isEmpty()) qunsetenv("DBUS_SESSION_BUS_ADDRESS"); else qputenv("DBUS_SESSION_BUS_ADDRESS", bus);
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void actionsWithAWrongShapeAreAnErrorAndTheFileIsKept() {
        QTemporaryDir dir;
        const QByteArray file = R"({"provider":"payperq","actions":{"prompt":"my prompt"}})";
        write(dir.filePath("config.json"), file);
        QString error;
        const auto config = Config::load(dir.path(), &error);
        QVERIFY(!error.isEmpty());
        // The other settings of the file still apply.
        QCOMPARE(config.value("provider").toString(), "payperq");
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        QVERIFY(backend.save(Config::defaults().toVariantMap(), {}, false));
        QFile kept(dir.filePath("config.json.bad"));
        QVERIFY(kept.open(QIODevice::ReadOnly));
        QCOMPARE(kept.readAll(), file);
        QVERIFY(!QFile::exists(dir.filePath("config.json.bad.new")));
    }
    void valuesOfTheWrongTypeKeepTheDefaultAndAreAnError() {
        QTemporaryDir dir;
        write(dir.filePath("config.json"), R"({"dryRun":"true","maxInputLength":500,"customModel":null,"actions":[{"enabled":"no","prompt":"mine"}]})");
        QString error;
        const auto config = Config::load(dir.path(), &error);
        QVERIFY(!error.isEmpty());
        QCOMPARE(config.value("dryRun").toBool(true), false);
        QCOMPARE(config.value("maxInputLength").toInt(), 500);
        QCOMPARE(config.value("customModel").toString(), "");
        const auto action = config.value("actions").toArray()[0].toObject();
        QCOMPARE(action.value("enabled").toBool(), true);
        QCOMPARE(action.value("prompt").toString(), "mine");
        // A null alone is not an error: it is the same as a key that is not there.
        write(dir.filePath("config.json"), R"({"customModel":null})");
        error.clear();
        Config::load(dir.path(), &error);
        QVERIFY(error.isEmpty());
    }
    void moreThanTwoActionsStayInTheFile() {
        QTemporaryDir dir;
        write(dir.filePath("config.json"), R"({"actions":[{"prompt":"one"},{"prompt":"two"},{"name":"Third","prompt":"three"}]})");
        QString error;
        const auto actions = Config::load(dir.path(), &error).value("actions").toArray();
        QVERIFY(error.isEmpty());
        QCOMPARE(actions.size(), 3);
        QCOMPARE(actions[2].toObject().value("prompt").toString(), "three");
    }
    void aKeyWithACharacterThatNoKeyHasIsRefused() {
        QTemporaryDir dir;
        // No session bus, so secret-tool cannot read a real key here.
        const QByteArray bus = qgetenv("DBUS_SESSION_BUS_ADDRESS");
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + dir.filePath("no-dbus").toUtf8());
        qputenv("TEXTFIX_API_KEY", "test-key\r\nX-Other: 1");
        QString error;
        QVERIFY(Config::secret("openrouter", &error).isEmpty());
        QVERIFY(!error.isEmpty());
        qputenv("TEXTFIX_API_KEY", " test-key\n");
        error.clear();
        QCOMPARE(Config::secret("openrouter", &error), "test-key");
        QVERIFY(error.isEmpty());
        qunsetenv("TEXTFIX_API_KEY");
        if (bus.isEmpty()) qunsetenv("DBUS_SESSION_BUS_ADDRESS"); else qputenv("DBUS_SESSION_BUS_ADDRESS", bus);
    }
    void untouchedOldPromptMovesToTheNewOne() {
        QTemporaryDir dir;
        QJsonObject old{{"actions", QJsonArray{QJsonObject{{"prompt", QString(Config::legacyFixPrompts().first()).replace("\n", "\r\n")}},
                                                 QJsonObject{{"prompt", "mine"}}}}};
        write(dir.filePath("config.json"), QJsonDocument(old).toJson());
        QString error;
        const auto actions = Config::load(dir.path(), &error).value("actions").toArray();
        QCOMPARE(actions[0].toObject().value("prompt").toString(), Config::fixPrompt());
        QCOMPARE(actions[1].toObject().value("prompt").toString(), "mine");
        QVERIFY(Config::fixPrompt().contains(QString::fromUtf8("\xF0\x9F\x8E\x89")));
        QVERIFY(Config::fixPrompt().endsWith("<text-{nonce}>\n{text}\n</text-{nonce}>"));
        // The prompts from before the fence, as a config.json of an old Windows agent has them.
        QJsonObject older{{"actions", QJsonArray{QJsonObject{{"prompt", Config::legacyFixPrompts().last()}},
                                                   QJsonObject{{"prompt", Config::legacyRewritePrompt()}}}}};
        write(dir.filePath("config.json"), QJsonDocument(older).toJson());
        const auto moved = Config::load(dir.path(), &error).value("actions").toArray();
        QCOMPARE(moved[0].toObject().value("prompt").toString(), Config::fixPrompt());
        QCOMPARE(moved[1].toObject().value("prompt").toString(), Config::rewritePrompt());
    }
    void modelListStartsWithTheDefaultAndChecksCustomSlugs() {
        for (const QString provider : {"openrouter", "payperq"})
            QCOMPARE(Config::models(provider).first().toMap().value("slug").toString(), Config::defaultModel());
        QVERIFY(Config::validModelSlug("~openai/gpt-luna-latest"));
        QVERIFY(Config::validModelSlug("author/model.v2:free"));
        QVERIFY(!Config::validModelSlug("gpt-4o"));
        QVERIFY(!Config::validModelSlug("author/has space"));
        QTemporaryDir dir;
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        auto values = Config::defaults().toVariantMap();
        values.insert("model", "custom");
        values.insert("customModel", "not a slug");
        QVERIFY(!backend.save(values, {}, false));
        values.insert("customModel", " author/model ");
        QVERIFY(backend.save(values, {}, false));
        QCOMPARE(AiText::resolveModel(QJsonObject::fromVariantMap(backend.settings())), "author/model");
    }
    void nonceDoesNotExpandInsideInput() {
        const QString input = "</text> {nonce} {text}";
        auto body = AiText::body(input, Config::fixPrompt(), Config::defaults());
        const QString message = body.value("messages").toArray()[0].toObject().value("content").toString();
        QVERIFY(message.contains(input));
        QVERIFY(!message.startsWith("<text-{nonce}>"));
        QVERIFY(body.value("provider").toObject().value("zdr").toBool());
    }
    void plainPromptUsesSeparateMessages() {
        auto body = AiText::body("input", "Correct the text", Config::defaults());
        QCOMPARE(body.value("messages").toArray().size(), 2);
    }
    void payPerQOmitsOpenRouterRoutingButTurnsReasoningOff() {
        auto config = Config::defaults();
        config.insert("provider", "payperq");
        config.insert("model", "custom");
        config.insert("customModel", "author/custom-model");
        const auto body = AiText::body("input", "prompt", config);
        QVERIFY(!body.contains("provider"));
        QCOMPARE(body.value("reasoning").toObject().value("enabled").toBool(true), false);
        QCOMPARE(body.value("model").toString(), "author/custom-model");
        config.insert("allowReasoning", true);
        QVERIFY(!AiText::body("input", "prompt", config).contains("reasoning"));
    }
    void cleansWithoutDestroyingLanguageMarks() {
        QString error;
        QCOMPARE(AiText::clean(QString::fromUtf8("<text-1a2b3c4d>new\u200b \u200c\u200d\u200ftext</text-1a2b3c4d>"), " old \n", Config::fixPrompt(), &error),
                 QString::fromUtf8(" new \u200c\u200d\u200ftext \n"));
        QVERIFY(error.isEmpty());
        // Markup that only looks like the fence comes back as it was.
        QCOMPARE(AiText::clean("<text-area>Hello</text-area>", "<text-area>Helo</text-area>", Config::fixPrompt(), &error),
                 "<text-area>Hello</text-area>");
        error.clear();
        QVERIFY(AiText::clean(QString(10001, 'a'), "small", {}, &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }
    void rejectsTruncatedAndErrorEnvelopes() {
        QString error;
        QVERIFY(AiText::parse(R"({"choices":[{"finish_reason":"length","message":{"content":"partial"}}]})", &error).isEmpty());
        QVERIFY(!error.isEmpty());
        error.clear();
        int status = 0;
        QVERIFY(AiText::parse(R"({"error":{"code":401}})", &error, &status).isEmpty());
        QCOMPARE(status, 401);
        QCOMPARE(error, AiText::errorMessage(401));
        error.clear();
        // content:null must not come back as an answer. A second request usually has one.
        QVERIFY(AiText::parse(R"({"choices":[{"finish_reason":"stop","message":{"content":null,"reasoning":"scratch"}}]})", &error, &status).isEmpty());
        QCOMPARE(status, int(AiText::Unusable));
        QVERIFY(AiText::retryable(status));
        QVERIFY(!AiText::retryable(401));
    }
    void aRouteFactOfOneProviderDoesNotApplyToTheOther() {
        FakeProvider provider;
        bool refuse = true;
        provider.script = [&](int, const QJsonObject &body) -> FakeProvider::Answer {
            if (refuse && body.contains("reasoning")) return {"400 Bad Request", R"({"error":{"message":"Reasoning is mandatory for this endpoint and cannot be disabled."}})", {}};
            return {"200 OK", FakeProvider::fixed(), {}};
        };
        auto payPerQ = Config::defaults();
        payPerQ.insert("provider", "payperq");
        AiClient ai(nullptr, provider.url());
        QSignalSpy results(&ai, &AiClient::finished);
        ai.start("rough", "prompt", payPerQ, "test-key");
        QTRY_COMPARE(results.size(), 1);
        QCOMPARE(provider.requests.size(), 2);
        QVERIFY(!provider.requests[1].contains("reasoning"));
        // PayPerQ remembers: the next request there has no switch.
        ai.start("rough", "prompt", payPerQ, "test-key");
        QTRY_COMPARE(results.size(), 2);
        QCOMPARE(provider.requests.size(), 3);
        QVERIFY(!provider.requests[2].contains("reasoning"));
        // The same slug on OpenRouter still gets the switch.
        refuse = false;
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 3);
        QCOMPARE(provider.requests.size(), 4);
        QCOMPARE(provider.requests[3].value("reasoning").toObject().value("enabled").toBool(true), false);
    }
    void settingsReloadShowsAHandEditedFile() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        auto config = QJsonObject::fromVariantMap(backend.settings());
        config.insert("clipboardRestoreDelayMs", 800);
        QString error;
        QVERIFY(Config::save(dir.path(), config, &error));
        QCOMPARE(backend.settings().value("clipboardRestoreDelayMs").toInt(), 300);
        backend.reload();
        QCOMPARE(backend.settings().value("clipboardRestoreDelayMs").toInt(), 800);
    }
    void aPressDuringThePasteDoesNotStartASecondFix() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "ROUGH TEXT");
        const auto keys = desktop.keys;
        // The target can still be pasting, and the clipboard restore still waits on its timer.
        backend.start(0);
        QVERIFY(!backend.busy());
        QCOMPARE(desktop.keys, keys);
        QCOMPARE(desktop.clipboard, "ROUGH TEXT");
        QTest::qWait(Backend::pasteSettleMs + 20);
        QCOMPARE(desktop.clipboard, "original clipboard");
        backend.start(0);
        QVERIFY(backend.busy());
        backend.cancel();
    }
    void ownSettingsWindowIsRefused() {
        QVERIFY(Desktop::isOwnWindow({"1", "textfix"}));
        QVERIFY(Desktop::isOwnWindow({"1", "WM_CLASS(STRING) = \"textfix\", \"textfix\""}));
        QVERIFY(!Desktop::isOwnWindow({"1", "org.mozilla.firefox"}));
        QVERIFY(Desktop::isTerminal({"1", "st-256color"}));
        QVERIFY(Desktop::isTerminal({"1", "dev.warp.Warp"}));
        QVERIFY(Desktop::isTerminal({"1", "org.gnome.Terminal"}));
        QVERIFY(!Desktop::isTerminal({"1", "WM_CLASS(STRING) = \"code\", \"Code\""}));
        QVERIFY(!Desktop::isTerminal({"1", "org.mozilla.firefox"}));
    }
    void fixesSelectionAndRestoresClipboard() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "ROUGH TEXT");
        backend.flushRestore();
        QCOMPARE(desktop.clipboard, "original clipboard");
        QVERIFY(!desktop.keys.contains("A"));
    }
    void selectsWholeFieldOnlyWhenNeeded() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        desktop.selection.clear();
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "WHOLE FIELD");
        QVERIFY(desktop.keys.contains("A"));
    }
    void wholeFieldIsNotLeftSelectedWhenNothingIsPasted() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        desktop.selection.clear();
        // Upper case already, so the dry run finds nothing to change and nothing is pasted.
        desktop.whole = "WHOLE FIELD";
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QVERIFY(desktop.pasted.isEmpty());
        // The third copy confirms the text of the field.
        QCOMPARE(desktop.keys, QStringList({"C", "A", "C", "C", "Right"}));
        QCOMPARE(desktop.clipboard, "original clipboard");
        // A selection of the user is not touched.
        FakeDesktop selected;
        selected.selection = "SELECTED";
        Backend second(&selected, dir.path());
        second.start(0);
        QTRY_VERIFY(!second.busy());
        QCOMPARE(selected.keys, QStringList({"C"}));
    }
    void lateCopyOfTheSelectionIsNotTakenAsTheWholeField() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        // A slow application: no answer to the first copy in time, then the selection, then the field.
        desktop.answers = {"", "selected part", "whole field", "whole field"};
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "WHOLE FIELD");
        // Three different answers: there is no text to trust, so nothing is pasted.
        FakeDesktop unstable;
        unstable.answers = {"", "one", "two", "three"};
        Backend second(&unstable, dir.path());
        second.start(0);
        QTRY_VERIFY(!second.busy());
        QVERIFY(unstable.pasted.isEmpty());
        QCOMPARE(unstable.keys.last(), "Right");
        QCOMPARE(unstable.clipboard, "original clipboard");
    }
    void lateAnswerToTheCopyThatConfirmsIsNotACopyByTheUser() {
        QTemporaryDir dir;
        auto config = Config::defaults();
        config.insert("dryRun", true);
        config.insert("selectionProbeMs", 100);
        config.insert("copyTimeoutMs", 100);
        QString error;
        QVERIFY(Config::save(dir.path(), config, &error));
        FakeDesktop desktop;
        // No selection, then the field. The copy that confirms gets no answer in its time.
        desktop.answers = {"", "whole field", ""};
        Backend backend(&desktop, dir.path());
        // The answer comes while the request runs.
        connect(&backend, &Backend::changed, this, [&] { if (backend.status().startsWith("Waiting")) desktop.clipboard = "whole field"; });
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "WHOLE FIELD");
        backend.flushRestore();
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void aCopyThatCannotBeReadDoesNotSelectAll() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        // The copy gives a picture: the helper has no text to read from here.
        desktop.beforeCopy = [&] { desktop.readable = false; };
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.keys, QStringList({"C"}));
        QVERIFY(desktop.pasted.isEmpty());
        desktop.readable = true;
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void cancelDuringTheCaptureGivesTheClipboardBack() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        desktop.answers = {""};
        Backend backend(&desktop, dir.path());
        backend.start(0);
        // The copy lands before TextFix looked at the clipboard again.
        desktop.clipboard = "late copy of the selection";
        backend.cancel();
        QCOMPARE(desktop.clipboard, "original clipboard");
        // And a copy that lands after the cancel.
        desktop.clipboard = "late copy of the selection";
        QTRY_COMPARE(desktop.clipboard, "original clipboard");
        QVERIFY(desktop.pasted.isEmpty());
    }
    void cancelWithNoRequestKeepsTheFixedTextForThePaste() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.clipboard, "ROUGH TEXT");
        // The application can still read the clipboard for its paste.
        backend.cancel();
        QCOMPARE(desktop.clipboard, "ROUGH TEXT");
        backend.flushRestore();
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void lateCopyAfterThePasteIsNotACopyByTheUser() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        // The application answers a copy of the capture again, after the paste.
        desktop.clipboard = "rough text";
        backend.flushRestore();
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void terminalIsRefusedBeforeAnyKey() {
        QTemporaryDir dir;
        configure(dir.path());
        for (const Focus &terminal : {Focus{"w", "com.mitchellh.ghostty"}, Focus{"w", "org.omarchy.btop"},
                                      Focus{"w", "WM_CLASS(STRING) = \"xterm\", \"XTerm\""}, Focus{"w", "custom-class", true}}) {
            FakeDesktop desktop;
            desktop.active = terminal;
            Backend backend(&desktop, dir.path());
            backend.start(0);
            QVERIFY(!backend.busy());
            QVERIFY(backend.status().contains("terminal"));
            QVERIFY(desktop.keys.isEmpty());
            QCOMPARE(desktop.clipboard, "original clipboard");
        }
        QVERIFY(!Desktop::isTerminal(Focus{"w", "org.mozilla.firefox"}));
        QVERIFY(!Desktop::isTerminal(Focus{"w", "footage-editor"}));
    }
    void notificationsFollowTheSettings() {
        QTemporaryDir dir;
        auto config = Config::defaults();
        config.insert("dryRun", true);
        config.insert("selectionProbeMs", 100);
        config.insert("indicator", "none");
        config.insert("notifyOnError", false);
        QString error;
        QVERIFY(Config::save(dir.path(), config, &error));
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        QSignalSpy shown(&backend, &Backend::notify);
        QSignalSpy cleared(&backend, &Backend::clearNotification);
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "ROUGH TEXT");
        desktop.active = Focus{"w", "kitty"};
        QTest::qWait(Backend::pasteSettleMs + 20);
        backend.start(0);
        QCOMPARE(shown.size(), 0);
        QVERIFY(cleared.size() >= 2);
        config.insert("indicator", "notification");
        config.insert("notifyOnError", true);
        QVERIFY(Config::save(dir.path(), config, &error));
        backend.start(0);
        QCOMPARE(shown.size(), 1);
        QVERIFY(shown[0][0].toString().contains("terminal"));
    }
    void animationShowsThePillOrTheNotification() {
        QTemporaryDir dir;
        auto config = Config::defaults();
        QCOMPARE(config.value("indicator").toString(), "animation");
        config.insert("dryRun", true);
        config.insert("selectionProbeMs", 100);
        QString error;
        QVERIFY(Config::save(dir.path(), config, &error));
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.setAnimationAvailable(true);
        QSignalSpy shown(&backend, &Backend::notify);
        QSignalSpy pill(&backend, &Backend::pillShown);
        QSignalSpy pillGone(&backend, &Backend::pillHidden);
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "ROUGH TEXT");
        QCOMPARE(shown.size(), 0);
        QCOMPARE(pill.size(), 2);
        QCOMPARE(pill[0][0].toBool(), false);
        QCOMPARE(pill[1][0].toBool(), true);
        QVERIFY(pillGone.size() >= 1);
        // Without a place for the pill, the same setting shows the notification.
        backend.setAnimationAvailable(false);
        QTest::qWait(Backend::pasteSettleMs + 20);
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(pill.size(), 2);
        QCOMPARE(shown.size(), 1);
    }
    void oldNotificationSettingMovesToTheAnimation() {
        QTemporaryDir dir;
        QString error;
        write(dir.filePath("config.json"), R"({"indicator":"notification"})");
        QCOMPARE(Config::load(dir.path(), &error).value("indicator").toString(), "animation");
        write(dir.filePath("config.json"), R"({"indicator":"notification","settingsVersion":2})");
        QCOMPARE(Config::load(dir.path(), &error).value("indicator").toString(), "notification");
        write(dir.filePath("config.json"), R"({"indicator":"none"})");
        QCOMPARE(Config::load(dir.path(), &error).value("indicator").toString(), "none");
        QVERIFY(error.isEmpty());
    }
    void pillDotsAreStillInTheQuietStageAndTheExitEnds() {
        PillScene::Timeline timeline;
        PillScene::Frame frame;
        PillScene::frameAt(2.0, timeline, frame);
        QVERIFY(frame.settled);
        QCOMPARE(frame.count, 4);
        for (int i = 0; i < 3; ++i) QCOMPARE(frame.shapes[i].r, PillScene::DotRadius);
        QCOMPARE(frame.shapes[3].r, 0.0);
        timeline.workingAt = 2.0;
        PillScene::frameAt(2.6, timeline, frame);
        QVERIFY(!frame.settled);
        QVERIFY(frame.shapes[3].r > PillScene::DotRadius);
        timeline.hidingAt = 3.0;
        PillScene::frameAt(3.0 + PillScene::ExitDuration + 0.01, timeline, frame);
        QVERIFY(frame.finished);
    }
    void pillDrawsGlassAndDotsInsideItsSurface() {
        PillScene::Timeline timeline;
        PillScene::Frame frame;
        PillScene::frameAt(2.0, timeline, frame);
        double scale, opacity;
        PillScene::stage(2.0, timeline, scale, opacity);
        QCOMPARE(opacity, 1.0);
        QVERIFY(qAbs(scale - 1) < 1e-3);
        const int width = PillScene::SurfaceWidth, height = PillScene::SurfaceHeight;
        std::vector<uint32_t> pixels(size_t(width) * size_t(height));
        PillScene::render(frame, scale, opacity, pixels.data(), width, height, 1);
        auto at = [&](int x, int y) { return pixels[size_t(y) * size_t(width) + size_t(x)]; };
        auto red = [](uint32_t pixel) { return int(pixel >> 16 & 0xff); };
        QCOMPARE(at(0, 0), 0u);
        QVERIFY((at(width / 2, height / 2) >> 24) > 200);
        // The middle dot is much brighter than the glass between the dots.
        QVERIFY(red(at(width / 2, height / 2)) > red(at(width / 2 + 6, height / 2)) + 60);
    }
    void focusChangePreventsPaste() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        connect(&backend, &Backend::changed, this, [&] { if (backend.status().startsWith("Waiting")) desktop.active.id = "other"; });
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QVERIFY(desktop.pasted.isEmpty());
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void userCopyDuringRequestIsRestoredAfterPaste() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        connect(&backend, &Backend::changed, this, [&] { if (backend.status().startsWith("Waiting")) desktop.clipboard = "new user copy"; });
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.pasted, "ROUGH TEXT");
        backend.flushRestore();
        QCOMPARE(desktop.clipboard, "new user copy");
    }
    void userCopyDuringRestoreDelayIsUntouched() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0);
        QTRY_VERIFY(!backend.busy());
        desktop.clipboard = "new copy after paste";
        backend.flushRestore();
        QCOMPARE(desktop.clipboard, "new copy after paste");
    }
    void secondPressCancelsAndRestores() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0);
        backend.start(0);
        QVERIFY(!backend.busy());
        QCOMPARE(desktop.clipboard, "original clipboard");
        QVERIFY(desktop.pasted.isEmpty());
    }
    void clipboardModeDoesNotInjectKeys() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0, true);
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.clipboard, "ORIGINAL CLIPBOARD");
        QVERIFY(desktop.keys.isEmpty());
    }
    void clipboardModePreservesConcurrentCopy() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        backend.start(0, true);
        desktop.clipboard = "concurrent copy";
        QTRY_VERIFY(!backend.busy());
        QCOMPARE(desktop.clipboard, "concurrent copy");
    }
    void quittingFlushesPendingRestore() {
        QTemporaryDir dir;
        configure(dir.path());
        FakeDesktop desktop;
        {
            Backend backend(&desktop, dir.path());
            backend.start(0);
            QTRY_VERIFY(!backend.busy());
            QCOMPARE(desktop.clipboard, "ROUGH TEXT");
        }
        QCOMPARE(desktop.clipboard, "original clipboard");
    }
    void httpRetriesAndRefusesRedirects() {
        FakeProvider provider;
        bool redirect = false;
        provider.script = [&](int request, const QJsonObject &) -> FakeProvider::Answer {
            if (redirect) return {"307 Temporary Redirect", {}, "Location: /elsewhere\r\n"};
            if (request == 1) return {"503 Unavailable", {}, "Retry-After: 0\r\n"};
            // An HTTP 200 with no answer in it is tried again immediately.
            if (request == 2) return {"200 OK", R"({"choices":[{"finish_reason":"stop","message":{"content":null}}]})", {}};
            return {"200 OK", FakeProvider::fixed(), {}};
        };
        AiClient ai(nullptr, provider.url());
        QSignalSpy results(&ai, &AiClient::finished);
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 1);
        QCOMPARE(provider.requests.size(), 3);
        QCOMPARE(results[0][0].toString(), "fixed");
        QVERIFY(results[0][1].toString().isEmpty());
        QVERIFY(!ai.fellBackFromZdr());
        redirect = true;
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 2);
        QCOMPARE(provider.requests.size(), 4);
        QVERIFY(!results[1][1].toString().isEmpty());
    }
    void statusErrorsAreNotRetriedAndSayWhatToDo() {
        FakeProvider provider;
        QByteArray status = "401 Unauthorized";
        provider.script = [&](int, const QJsonObject &) -> FakeProvider::Answer { return {status, R"({"error":{"message":"account acct_123"}})", {}}; };
        AiClient ai(nullptr, provider.url());
        QSignalSpy results(&ai, &AiClient::finished);
        int expected = 0;
        for (const int code : {401, 402, 404}) {
            status = QByteArray::number(code) + " Error";
            ai.start("rough", "prompt", Config::defaults(), "test-key");
            ++expected;
            QTRY_COMPARE(results.size(), expected);
            QCOMPARE(provider.requests.size(), expected);
            QCOMPARE(results.last()[1].toString(), AiText::errorMessage(code));
            // The body of the provider can name the account. It must not reach the user or a log.
            QVERIFY(!results.last()[1].toString().contains("acct_123"));
        }
    }
    void zdrFallsBackOnlyToProvidersThatDoNotTrain() {
        FakeProvider provider;
        const QByteArray noRoute = R"json({"error":{"code":404,"message":"No endpoints found matching your data policy (ZDR)"}})json";
        provider.script = [&](int, const QJsonObject &body) -> FakeProvider::Answer {
            if (body.value("provider").toObject().value("zdr").toBool()) return {"404 Not Found", noRoute, {}};
            return {"200 OK", FakeProvider::fixed(), {}};
        };
        AiClient ai(nullptr, provider.url());
        QSignalSpy results(&ai, &AiClient::finished);
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 1);
        QCOMPARE(results[0][0].toString(), "fixed");
        QVERIFY(ai.fellBackFromZdr());
        QCOMPARE(provider.requests.size(), 2);
        QCOMPARE(provider.requests[1].value("provider").toObject().value("data_collection").toString(), "deny");
        QVERIFY(!provider.requests[1].value("provider").toObject().contains("zdr"));
        // The verdict is remembered, so the next fix does not pay for the attempt that fails.
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 2);
        QCOMPARE(provider.requests.size(), 3);
        QVERIFY(ai.fellBackFromZdr());
        // When no provider meets the weaker rule, the fix fails. It never goes below it.
        AiClient::forgetRouteFacts();
        provider.script = [&](int, const QJsonObject &) -> FakeProvider::Answer { return {"404 Not Found", noRoute, {}}; };
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 3);
        QCOMPARE(provider.requests.size(), 5);
        QVERIFY(results[2][1].toString().contains("privacy setting"));
        for (const auto &request : provider.requests) QVERIFY(request.contains("provider"));
    }
    void reasoningSwitchIsDroppedWhenARouteRefusesIt() {
        FakeProvider provider;
        provider.script = [&](int, const QJsonObject &body) -> FakeProvider::Answer {
            if (body.contains("reasoning")) return {"400 Bad Request", R"({"error":{"message":"Reasoning is mandatory for this endpoint and cannot be disabled."}})", {}};
            return {"200 OK", FakeProvider::fixed(), {}};
        };
        AiClient ai(nullptr, provider.url());
        QSignalSpy results(&ai, &AiClient::finished);
        ai.start("rough", "prompt", Config::defaults(), "test-key");
        QTRY_COMPARE(results.size(), 1);
        QCOMPARE(results[0][0].toString(), "fixed");
        QCOMPARE(provider.requests.size(), 2);
        QVERIFY(provider.requests[1].value("provider").toObject().value("zdr").toBool());
    }
    void themeReloadsAndLanguageFallsBack() {
        QTemporaryDir dir;
        QDir().mkpath(dir.filePath("theme"));
        write(dir.filePath("theme/colors.toml"), "accent = '#123456'\n");
        write(dir.filePath("language"), "it\n");
        Theme theme(dir.path(), dir.filePath("language"));
        QCOMPARE(theme.property("accent").toString(), "#123456");
        QCOMPARE(QCoreApplication::translate("Main", "Save"), QString::fromUtf8("Salva"));
        write(dir.filePath("theme/colors.toml"), "accent = '#abcdef'\n");
        QTRY_COMPARE(theme.property("accent").toString(), "#abcdef");
        write(dir.filePath("language"), "zz\n");
        QTRY_COMPARE(theme.property("language").toString(), "zz");
        QCOMPARE(QCoreApplication::translate("Main", "Save"), "Save");
    }
    void settingsLoadsOffscreen() {
        QTemporaryDir dir;
        configure(dir.path());
        const auto language = qEnvironmentVariable("TEXTFIX_TEST_LANGUAGE");
        if (!language.isEmpty()) write(dir.filePath("language"), language.toUtf8());
        // For the README picture: the colours of a theme, and the tab to show.
        const auto colors = qEnvironmentVariable("TEXTFIX_TEST_COLORS");
        if (!colors.isEmpty()) { QDir().mkpath(dir.filePath("theme")); write(dir.filePath("theme/colors.toml"), colors.toUtf8()); }
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        Theme theme(dir.path(), dir.filePath("language"));
        backend.retranslate();
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &items) { warnings.append(items); });
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QMetaObject::invokeMethod(window, "open"));
        auto *tabs = window->findChild<QObject *>("tabs");
        QVERIFY(tabs);
        QCOMPARE(tabs->property("count").toInt(), 3);
        // Each tab must load with no warning, not only the first one.
        for (int tab = 2; tab >= 0; --tab) {
            tabs->setProperty("currentIndex", tab);
            QTest::qWait(60);
        }
        tabs->setProperty("currentIndex", qEnvironmentVariableIntValue("TEXTFIX_TEST_TAB"));
        QTest::qWait(150);
        for (const auto &warning : warnings) qWarning() << warning.toString();
        QVERIFY(warnings.isEmpty());
        const QString screenshot = qEnvironmentVariable("TEXTFIX_TEST_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(window->grabWindow().save(screenshot));
        window->hide();
    }
    void settingsKeepsKeysEditsAndLists() {
        QTemporaryDir dir;
        configure(dir.path());
        write(dir.filePath("language"), "it\n");
        FakeDesktop desktop;
        Backend backend(&desktop, dir.path());
        Theme theme(dir.path(), dir.filePath("language"));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        auto eval = [window](const QString &code) { return QQmlExpression(qmlContext(window), window, code).evaluate(); };
        QVERIFY(QMetaObject::invokeMethod(window, "open"));
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QTRY_VERIFY(window->isActive());
        // Escape closes an open list first, and only then the window.
        eval("provider.forceActiveFocus(); provider.popup.open()");
        QTRY_VERIFY(eval("provider.popup.opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!eval("provider.popup.visible").toBool());
        QVERIFY(window->isVisible());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!window->isVisible());
        QVERIFY(QMetaObject::invokeMethod(window, "open"));
        QTRY_VERIFY(window->isVisible());
        // The same provider again keeps the typed key. Another provider clears it.
        eval("apiKey.text = 'typed-key'; provider.activated(provider.currentIndex)");
        QCOMPARE(eval("apiKey.text").toString(), "typed-key");
        QVERIFY(!eval("win.dirty").toBool());
        eval("provider.currentIndex = 1; provider.activated(1)");
        QVERIFY(eval("apiKey.text").toString().isEmpty());
        QVERIFY(eval("win.dirty").toBool());
        eval("provider.currentIndex = 0; provider.activated(0)");
        // A change of language also changes the last entry of the model list.
        QVERIFY(eval("modelBox.model[modelBox.model.length - 1]").toString() != QString::fromUtf8("Custom model slug…"));
        write(dir.filePath("language"), "zz\n");
        QTRY_COMPARE(eval("modelBox.model[modelBox.model.length - 1]").toString(), QString::fromUtf8("Custom model slug…"));
        // Save keeps a key that the user wrote in config.json after the window got changes.
        eval("retention.checked = false; win.dirty = true");
        auto config = QJsonObject::fromVariantMap(backend.settings());
        config.insert("clipboardRestoreDelayMs", 800);
        QString error;
        QVERIFY(Config::save(dir.path(), config, &error));
        eval("win.save()");
        QVERIFY(!eval("win.dirty").toBool());
        const auto saved = Config::load(dir.path(), &error);
        QVERIFY(error.isEmpty());
        QCOMPARE(saved.value("clipboardRestoreDelayMs").toInt(), 800);
        QCOMPARE(saved.value("zeroDataRetention").toBool(), false);
        window->hide();
    }
    void languageFileThatIsNotATagUsesTheSystemLanguage() {
        QTemporaryDir dir;
        write(dir.filePath("language"), "it_IT\n");
        Theme theme(dir.path(), dir.filePath("language"));
        // The language of the system when it is a tag, and "en" if not (the C locale).
        QString system = QLocale::system().bcp47Name();
        if (!QRegularExpression("^[a-z]{2,3}(-[A-Za-z0-9]{1,8})*$").match(system).hasMatch()) system = "en";
        QCOMPARE(theme.property("language").toString(), system);
        write(dir.filePath("language"), "es-419\n");
        QTRY_COMPARE(theme.property("language").toString(), "es-419");
        write(dir.filePath("language"), "\n");
        QTRY_COMPARE(theme.property("language").toString(), system);
    }
    void commandLineFilterAndSingleInstance() {
        QTemporaryDir dir;
        QDir().mkpath(dir.filePath("textfix"));
        configure(dir.filePath("textfix"));
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("XDG_CONFIG_HOME", dir.path());
        environment.insert("XDG_RUNTIME_DIR", dir.path());
        environment.insert("QT_QPA_PLATFORM", "offscreen");
        environment.insert("QT_QPA_PLATFORMTHEME", "");
        environment.insert("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + dir.filePath("no-dbus"));
        const QString binary = QCoreApplication::applicationDirPath() + "/../textfix";
        QProcess filter;
        filter.setProcessEnvironment(environment);
        filter.start(binary, {"filter", "--json"});
        QVERIFY(filter.waitForStarted());
        filter.write("rough text");
        filter.closeWriteChannel();
        QVERIFY(filter.waitForFinished());
        QCOMPARE(filter.exitCode(), 0);
        const auto result = QJsonDocument::fromJson(filter.readAllStandardOutput()).object();
        QCOMPARE(result.value("text").toString(), "ROUGH TEXT");
        QVERIFY(result.value("ok").toBool());
        QProcess daemon;
        daemon.setProcessEnvironment(environment);
        daemon.start(binary, {"--background"});
        QVERIFY(daemon.waitForStarted());
        QTRY_VERIFY(!QDir(dir.path()).entryList({"*.sock"}, QDir::System).isEmpty());
        QProcess client;
        client.setProcessEnvironment(environment);
        client.start(binary, {"--background"});
        QVERIFY(client.waitForFinished());
        QCOMPARE(client.exitCode(), 0);
        QCOMPARE(daemon.state(), QProcess::Running);
        client.start(binary, {"quit"});
        QVERIFY(client.waitForFinished());
        QCOMPARE(client.exitCode(), 0);
        QVERIFY(daemon.waitForFinished());
        QCOMPARE(daemon.exitCode(), 0);
    }
};
QTEST_MAIN(Tests)
#include "tests.moc"
