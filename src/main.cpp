// drover — a floating indicator of your herdr agents, on every workspace.

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QGuiApplication>
#include <QIcon>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QStandardPaths>
#include <memory>
#include <QThread>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QtQml/qqml.h>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QUrl>
#include <unistd.h>

#include "asker.h"
#include "backend.h"
#include "timeline.h"
#include "hook.h"
#include "surface.h"
#include "terminalview.h"
#include "freshtheme.h"
#include "terminalfont.h"
#include "theme.h"
#include "translator.h"

namespace {

// `drover hook`: Claude Code runs it before a question dialog and with a
// permission prompt (see hook.h). It needs no window, and never fails the
// agent: anything unexpected prints nothing, and Claude asks itself.
int runHook(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    QFile in;
    if (!in.open(stdin, QIODevice::ReadOnly))
        return 0;
    const QByteArray input = in.readAll();
    QHash<QString, QString> env;
    const auto system = QProcessEnvironment::systemEnvironment();
    for (const QString &key : system.keys())
        env.insert(key, system.value(key));
    const QByteArray output = Hook::run(input, env);
    if (!output.isEmpty()) {
        fwrite(output.constData(), 1, output.size(), stdout);
        fflush(stdout);
    }
    return 0;
}

// `drover hooks install|uninstall|status [claude|agy|all]`: drover's hooks in
// supported agents' global settings (Claude Code and Antigravity CLI).
int runHooks(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    const QString action = argc > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("status");
    const QString target = argc > 3 ? QString::fromLocal8Bit(argv[3]).toLower() : QStringLiteral("all");
    if (action != "install" && action != "uninstall" && action != "status") {
        fprintf(stderr, "usage: drover hooks [install|uninstall|status] [claude|agy|all]\n");
        return 1;
    }
    if (target != "all" && target != "claude" && target != "agy") {
        fprintf(stderr, "drover: unknown agent '%s' (supported: claude, agy, all)\n", qPrintable(target));
        return 1;
    }
    const QString claudeDir = qEnvironmentVariable("CLAUDE_CONFIG_DIR", QDir::homePath() + "/.claude");
    const QString claudeSettings = claudeDir + "/settings.json";
    const QString agyDir = QDir::homePath() + "/.gemini/config";
    const QString agyHooks = agyDir + "/hooks.json";
    const bool hasAgy = !QStandardPaths::findExecutable("agy").isEmpty() || QDir(agyDir).exists();
    const bool doClaude = target == "claude" || target == "all";
    const bool doAgy = target == "agy" || (target == "all" && hasAgy);

    if (action == "status") {
        if (target == "claude") {
            printf("%s\n", Hook::installed(claudeSettings) ? "installed" : "not installed");
        } else if (target == "agy") {
            printf("%s\n", Hook::installedAgy(agyHooks) ? "installed" : "not installed");
        } else {
            printf("claude: %s\n", Hook::installed(claudeSettings) ? "installed" : "not installed");
            if (doAgy)
                printf("agy: %s\n", Hook::installedAgy(agyHooks) ? "installed" : "not installed");
        }
        return 0;
    }

    int rc = 0;
    if (doClaude) {
        const QString error = action == "install" ? Hook::install(claudeSettings) : Hook::uninstall(claudeSettings);
        if (!error.isEmpty()) {
            fprintf(stderr, "drover: claude: %s\n", qPrintable(error));
            rc = 1;
        } else if (action == "install") {
            printf("Added drover's hooks to %s. Claude agents started from now on ask on drover's stage.\n",
                   qPrintable(claudeSettings));
        } else {
            printf("Took drover's hooks out of %s.\n", qPrintable(claudeSettings));
        }
    }
    if (doAgy) {
        const QString error = action == "install" ? Hook::installAgy(agyHooks) : Hook::uninstallAgy(agyHooks);
        if (!error.isEmpty()) {
            fprintf(stderr, "drover: agy: %s\n", qPrintable(error));
            rc = 1;
        } else if (action == "install") {
            printf("Added drover's hook to %s. Antigravity agents started from now on send end-of-turn questions to drover's stage.\n",
                   qPrintable(agyHooks));
        } else {
            printf("Took drover's hook out of %s.\n", qPrintable(agyHooks));
        }
    }
    return rc;
}

void printUsage(FILE *out) {
    fprintf(out, "usage: drover [open|toggle|fullscreen|pick|quit|hooks]\n");
}

} // namespace

int main(int argc, char *argv[]) {
    // Before anything else: the hook runs inside an agent's pane and needs
    // its herdr variables.
    if (argc >= 2 && qstrcmp(argv[1], "hook") == 0)
        return runHook(argc, argv);
    if (argc >= 2 && qstrcmp(argv[1], "hooks") == 0)
        return runHooks(argc, argv);

    // Checked before QGuiApplication, which aborts where there is no display
    // (ssh, an agent's shell): asking for help must work there too.
    const bool bare = argc < 2;
    const QString command = bare ? QStringLiteral("toggle") : QString::fromLocal8Bit(argv[1]);
    if (command == "help" || command == "--help" || command == "-h") {
        printUsage(stdout);
        return 0;
    }
    if (command != "toggle" && command != "quit" && command != "open" && command != "pick"
        && command != "fullscreen") {
        printUsage(stderr);
        return 1;
    }

    // herdr talks to the session of the pane it runs in. Started from inside a
    // herdr pane, drover must still see, and attach to, the whole session.
    for (const char *name : {"HERDR_ENV", "HERDR_PANE_ID", "HERDR_TAB_ID", "HERDR_WORKSPACE_ID"})
        qunsetenv(name);

    QGuiApplication app(argc, argv);
    app.setApplicationName("drover");
    app.setApplicationVersion("0.9.2");

    // Matches the window to drover.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon.
    app.setDesktopFileName("drover");
    app.setWindowIcon(QIcon::fromTheme("drover"));

    // One indicator per session: starting drover again (from the launcher, a
    // key binding, or `drover toggle`) opens or closes the running one's
    // panel, and `drover quit` stops it. A bare `drover` (autostart) starts
    // with the panel closed; `open` or `toggle` start with it open, and
    // `fullscreen` with it over the whole screen.
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    const QString serverName = QStringLiteral("drover-%1").arg(getuid());

    // The lock decides which start becomes the indicator, so two starts at the
    // same moment (autostart and a key press) can't both end up running.
    QLockFile lock(runtime + "/drover.lock");
    if (!lock.tryLock(0)) {
        // Another drover runs or is starting; hand it the command once its
        // server listens.
        for (int attempt = 0; attempt < 30; ++attempt) {
            QLocalSocket socket;
            socket.connectToServer(serverName);
            if (socket.waitForConnected(200)) {
                socket.write(command.toUtf8() + '\n');
                socket.waitForBytesWritten(300);
                return 0;
            }
            QThread::msleep(100);
        }
        fprintf(stderr, "drover: another drover holds %s but doesn't answer\n", qPrintable(lock.fileName()));
        return 1;
    }
    if (command == "quit")
        return 0;
    QLocalServer::removeServer(serverName);
    QLocalServer server;
    if (!server.listen(serverName))
        fprintf(stderr, "drover: can't listen on %s, so starting drover again won't reach this one\n",
                qPrintable(serverName));

    // The indicator is the whole app; losing its window for a moment (an
    // output going away) must not end it.
    app.setQuitOnLastWindowClosed(false);

    QQuickStyle::setStyle("Basic");
    // The panel's text rasterized like the terminal's, not as distance fields.
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);

    // All text in the terminal's font and size, like the agents' own screens.
    app.setFont(TerminalFont::read(QDir::homePath()));

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    qmlRegisterType<TerminalView>("Drover", 1, 0, "TerminalView");

    Theme theme;
    Backend backend;
    Surface surface;

    // Fresh, the editor beside the agents, wears the Omarchy theme too.
    std::unique_ptr<FreshTheme> freshTheme;
    const QString fresh = QStandardPaths::findExecutable("fresh");
    if (backend.editor() == "fresh" && !fresh.isEmpty())
        freshTheme.reset(new FreshTheme(&theme, QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
                                                    + "/fresh/themes", fresh));

    // The agents' questions, on drover's stage.
    Asker asker;
    asker.setHold(Asker::readHold(QDir::homePath() + "/.config/drover/config"));
    asker.setLook(Asker::readLook(QDir::homePath() + "/.config/drover/config"));
    asker.setReplies(Asker::readReplies(QDir::homePath() + "/.config/drover/config"));
    QObject::connect(&asker, &Asker::typeRequested, &backend, &Backend::typeInto);
    QObject::connect(&asker, &Asker::paneReadRequested, &backend, &Backend::readPane);
    QObject::connect(&backend, &Backend::paneRead, &asker, &Asker::setPaneText);
    QObject::connect(&asker, &Asker::terminalAnswerRequested, &backend, &Backend::answerTerminal);
    QObject::connect(&asker, &Asker::listingWanted, &backend, &Backend::refresh);
    if (!asker.listen(Hook::serverName()))
        fprintf(stderr, "drover: can't listen on %s, so agents ask in their terminals\n", qPrintable(Hook::serverName()));
    QObject::connect(&backend, &Backend::listed, &asker, &Asker::agentsListed);
    QObject::connect(&asker, &Asker::askingChanged, &backend, [&] { backend.setAsking(asker.askingPanes()); });

    // The selected agent's conversation, in points, for the overview.
    Timeline timeline;
    timeline.setSummaryModel(Timeline::readSummaryModel(QDir::homePath() + "/.config/drover/config"));
    QObject::connect(&translator, &Translator::changed, &timeline, &Timeline::reload);
    QObject::connect(&backend, &Backend::transcriptCopied, &timeline, &Timeline::reload);

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.rootContext()->setContextProperty("surface", &surface);
    engine.rootContext()->setContextProperty("asker", &asker);
    engine.rootContext()->setContextProperty("timeline", &timeline);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // The window is created hidden, so it becomes a layer surface before it is
    // ever mapped.
    auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
    surface.attach(window);
    window->show();
    // Whether the user looks at an agent's pane: drover's panel shows it, or
    // the herdr window is in front with that pane focused.
    asker.setWatching([&backend, window](const QString &pane) {
        if (window->property("expanded").toBool() && backend.selected() == pane)
            return true;
        bool focused = false;
        for (const auto &agent : backend.listedAgents())
            focused = focused || (agent.paneId == pane && agent.focused);
        if (!focused)
            return false;
        QProcess hyprctl;
        hyprctl.start("hyprctl", {"activewindow", "-j"});
        if (!hyprctl.waitForFinished(300))
            return false;
        return QString::fromUtf8(hyprctl.readAllStandardOutput()).contains("herdr", Qt::CaseInsensitive);
    });

    if (command == "pick")
        QMetaObject::invokeMethod(window, "openPicker");
    else if (command == "fullscreen")
        QMetaObject::invokeMethod(window, "toggleFullscreen");
    else if (!bare)
        QMetaObject::invokeMethod(window, "setExpanded", Q_ARG(QVariant, true));

    QObject::connect(&server, &QLocalServer::newConnection, &server, [&server, window] {
        while (auto *socket = server.nextPendingConnection()) {
            QObject::connect(socket, &QLocalSocket::readyRead, socket, [socket, window] {
                const QString message = QString::fromUtf8(socket->readAll()).trimmed();
                if (message == "quit")
                    QGuiApplication::quit();
                else if (message == "open")
                    QMetaObject::invokeMethod(window, "setExpanded", Q_ARG(QVariant, true));
                else if (message == "pick")
                    QMetaObject::invokeMethod(window, "openPicker");
                else if (message == "fullscreen")
                    QMetaObject::invokeMethod(window, "toggleFullscreen");
                else
                    QMetaObject::invokeMethod(window, "toggle");
            });
            QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        }
    });

    return app.exec();
}
