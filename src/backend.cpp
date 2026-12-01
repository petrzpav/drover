#include "backend.h"
#include <QMimeData>
#include <QImage>
#include <QGuiApplication>
#include <QClipboard>


#include <QDateTime>
#include <algorithm>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusObjectPath>
#include <QDBusArgument>
#include <QDir>
#include <QDirIterator>
#include <QUrl>
#include <QUuid>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QStandardPaths>

Backend::Backend(const QString &herdr, const QString &hyprctl, QObject *parent)
    : QObject(parent), m_herdrOverride(herdr), m_hyprctlOverride(hyprctl), m_agentKind("claude") {
    // A fake herdr (the tests) gets no real config and no real herdr socket,
    // so nothing it does can reach the user's session.
    if (herdr.isEmpty()) {
        const QString config = QDir::homePath() + "/.config/drover/config";
        m_agentKind = readAgentKind(config);
        const QStringList configured = readAgentKinds(config);
        m_agentKinds = configured.isEmpty() ? discoverAgentKinds(m_agentKind) : configured;
        if (!m_agentKinds.contains(m_agentKind))
            m_agentKinds.prepend(m_agentKind);
        m_indicator = readIndicator(config);
        m_editor = readEditor(config);
        m_closeAction = readCloseAction(config);
        m_socketPath = qEnvironmentVariable("HERDR_SOCKET_PATH", QDir::homePath() + "/.config/herdr/herdr.sock");
        setOrderFile(QDir::homePath() + "/.local/state/drover/order");
        m_ssh = QStandardPaths::findExecutable("ssh");
    } else {
        m_agentKinds = {m_agentKind};
    }
    // A listing takes a few milliseconds, so a one-second poll is cheap and far
    // simpler than herdr's per-pane event subscriptions.
    m_poll.setInterval(1000);
    connect(&m_poll, &QTimer::timeout, this, &Backend::refresh);
    m_poll.start();
    m_sheepClock.setInterval(50);
    m_eventRefresh.setSingleShot(true);
    m_eventRefresh.setInterval(15);
    connect(&m_eventRefresh, &QTimer::timeout, this, &Backend::refresh);
    m_vanishCheck.setSingleShot(true);
    m_vanishCheck.setInterval(3000);
    connect(&m_vanishCheck, &QTimer::timeout, this, &Backend::refresh);

    // Another agent, or none: the panel shows the agent again.
    connect(this, &Backend::selectedChanged, this, [this] {
        if (m_editing || !m_editorTerminal.isEmpty()) {
            m_editing = false;
            m_editorPane.clear();
            m_editorTerminal.clear();
            emit editorChanged();
        }
        shellClosed();
    });

    m_noticeTimer.setSingleShot(true);
    m_noticeTimer.setInterval(5000);
    connect(&m_noticeTimer, &QTimer::timeout, this, [this] { setNotice({}, false); });

    // herdr's saved machines change rarely; they are looked up now and then.
    m_machineList.setInterval(5 * 60 * 1000);
    connect(&m_machineList, &QTimer::timeout, this, &Backend::listMachines);
    m_machineList.start();
    m_mirrorRoot = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + "/drover/machines";
    m_mirrorTimer.setInterval(1000);
    connect(&m_mirrorTimer, &QTimer::timeout, this, &Backend::syncTranscript);
    connect(this, &Backend::selectedChanged, this, [this] {
        if (m_mirroring)
            QTimer::singleShot(0, this, &Backend::syncTranscript);
    });

    refresh();
    listMachines();
}

// Looked up on every use, so installing herdr or Hyprland later needs no restart.
QString Backend::herdr() const {
    return m_herdrOverride.isEmpty() ? QStandardPaths::findExecutable("herdr") : m_herdrOverride;
}

QString Backend::hyprctl() const {
    return m_hyprctlOverride.isEmpty() ? QStandardPaths::findExecutable("hyprctl") : m_hyprctlOverride;
}

QString Backend::selectedTitle() const {
    const int row = selectedIndex();
    return row < 0 ? QString() : m_model.agents().at(row).title;
}

QString Backend::selectedTerminal() const {
    const int row = selectedIndex();
    return row < 0 ? QString() : m_model.agents().at(row).terminalId;
}

QString Backend::selectedKind() const {
    const int row = selectedIndex();
    return row < 0 ? QString() : m_model.agents().at(row).kind;
}

QString Backend::selectedSession() const {
    const int row = selectedIndex();
    return row < 0 ? QString() : m_model.agents().at(row).sessionId;
}

QString Backend::selectedMachine() const {
    const int row = selectedIndex();
    return row < 0 ? QString() : m_model.agents().at(row).machine;
}

QString Backend::selectedStatus() const {
    const int row = selectedIndex();
    return row < 0 ? QString() : m_model.agents().at(row).status;
}

void Backend::run(const QString &program, const QStringList &arguments, Done done, int timeout) {
    auto *process = new QProcess(this);
    // herdr talks to the session of the pane it runs in; drover may be started
    // from inside a herdr pane, and must still see the whole local session.
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &name : {"HERDR_ENV", "HERDR_PANE_ID", "HERDR_TAB_ID", "HERDR_WORKSPACE_ID"})
        environment.remove(name);
    process->setProcessEnvironment(environment);

    auto *timer = new QTimer(process);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, process, [process] {
        process->setProperty("timedOut", true);
        process->kill();
    });
    connect(process, &QProcess::finished, this, [process, done](int code, QProcess::ExitStatus status) {
        if (process->property("timedOut").toBool())
            done(TimedOut, {}, {});
        else
            done(status == QProcess::NormalExit ? code : -1, process->readAllStandardOutput(),
                 process->readAllStandardError());
        process->deleteLater();
    });
    connect(process, &QProcess::errorOccurred, this, [process, done](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        done(-1, {}, process->errorString().toUtf8());
        process->deleteLater();
    });
    process->start(program, arguments);
    timer->start(timeout > 0 ? timeout : m_timeout);
}

QString Backend::shellQuote(const QString &text) {
    QString quoted = text;
    quoted.replace('\'', QStringLiteral("'\\''"));
    return '\'' + quoted + '\'';
}

static const QString findRemoteHerdr = QStringLiteral(R"(h="$HOME/.local/bin/herdr"; [ -x "$h" ] || h=herdr; )");

QString Backend::remoteHerdr(const QStringList &arguments) {
    QString command = findRemoteHerdr + QStringLiteral("exec \"$h\"");
    for (const QString &argument : arguments)
        command += ' ' + shellQuote(argument);
    return command;
}

// One connection per machine, kept open a while and shared by every call:
// a call then takes tens of milliseconds instead of a new handshake. Nothing
// may ask for a password or a host key; a machine that needs one is skipped.
QStringList Backend::sshArguments(const Machine &machine) const {
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    return {"-q",
            "-o", "BatchMode=yes",
            "-o", "ConnectTimeout=4",
            "-o", "ServerAliveInterval=10",
            "-o", "ServerAliveCountMax=2",
            "-o", "ControlMaster=auto",
            "-o", "ControlPath=" + (runtime.isEmpty() ? QDir::tempPath() : runtime) + "/drover-ssh-%C",
            "-o", "ControlPersist=300",
            "-p", QString::number(machine.port),
            machine.user.isEmpty() ? machine.host : machine.user + '@' + machine.host};
}

const Backend::Machine *Backend::machine(const QString &label) const {
    for (const auto &machine : m_machines)
        if (machine.label == label)
            return &machine;
    return nullptr;
}

void Backend::runHerdr(const QString &machineLabel, const QStringList &arguments, Done done, int timeout) {
    if (machineLabel.isEmpty()) {
        run(herdr(), arguments, done, timeout);
        return;
    }
    const Machine *target = machine(machineLabel);
    if (!target || m_ssh.isEmpty()) {
        done(-1, {}, tr("%1 is not one of herdr's machines.").arg(machineLabel).toUtf8());
        return;
    }
    run(m_ssh, sshArguments(*target) << remoteHerdr(arguments), done, timeout > 0 ? timeout : 8000);
}

QString Backend::attachProgram(const QString &machineLabel) const {
    return machineLabel.isEmpty() ? herdr() : m_ssh;
}

QStringList Backend::attachArguments(const QString &machineLabel, const QString &terminalId) const {
    const QStringList attach{"terminal", "attach", terminalId, "--takeover"};
    if (machineLabel.isEmpty())
        return attach;
    const Machine *target = machine(machineLabel);
    if (!target)
        return {};
    return QStringList{"-tt"} + sshArguments(*target) << remoteHerdr(attach);
}

QList<Backend::Machine> Backend::parseMachines(const QByteArray &json) {
    QList<Machine> machines;
    for (const auto &value : QJsonDocument::fromJson(json).array()) {
        const auto object = value.toObject();
        const QUrl target(object.value("target").toString());
        const QString label = object.value("label").toString();
        // Only plain names: the label prefixes pane ids and shows in the list.
        static const QRegularExpression name("^[A-Za-z0-9_.-]+$");
        if (!object.value("enabled").toBool(true) || target.scheme() != "ssh" || target.host().isEmpty()
            || !name.match(label).hasMatch())
            continue;
        machines.append({label, target.userName(), target.host(), target.port(22)});
    }
    return machines;
}

void Backend::listMachines() {
    const QString program = herdr();
    if (m_ssh.isEmpty() || program.isEmpty())
        return;
    run(program, {"machine", "list", "--json"}, [this](int code, const QByteArray &out, const QByteArray &) {
        if (code == 0)
            setMachines(parseMachines(out));
    });
}

// Each machine is listed every two seconds while it answers. After two
// failures in a row (one lost answer doesn't count) its agents go, and it is
// tried every fifteen seconds until it answers again (a phone asleep or away).
void Backend::setMachines(const QList<Machine> &machines) {
    if (machines == m_machines)
        return;
    m_machines = machines;
    for (auto it = m_machineWatch.begin(); it != m_machineWatch.end();) {
        if (!machine(it.key())) {
            delete it->timer;
            m_remote.remove(it.key());
            it = m_machineWatch.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto &machine : std::as_const(m_machines)) {
        if (m_machineWatch.contains(machine.label))
            continue;
        auto *timer = new QTimer(this);
        timer->setInterval(2000);
        const QString label = machine.label;
        connect(timer, &QTimer::timeout, this, [this, label] { pollMachine(label); });
        m_machineWatch.insert(label, {timer, false, 0});
        timer->start();
        pollMachine(label);
    }
    showAgents();
}

QList<Agent> Backend::parseRemoteListing(const QByteArray &out, const QString &machine, QString *error) {
    const QList<QByteArray> parts = out.split('\n');
    QList<QByteArray> sections{{}};
    for (const QByteArray &line : parts) {
        if (line.trimmed() == "@@drover@@")
            sections.append(QByteArray());
        else
            sections.last() += line + '\n';
    }
    if (sections.size() != 3) {
        if (error)
            *error = tr("unexpected answer from %1.").arg(machine);
        return {};
    }
    QList<Agent> agents = parseAgents(sections.at(1).trimmed(), parseWorkspaces(sections.at(0).trimmed()),
                                      QString::fromUtf8(sections.at(2)).trimmed(), error);
    for (auto &agent : agents) {
        agent.machine = machine;
        agent.paneId = machine + '/' + agent.pane;
    }
    return agents;
}

void Backend::pollMachine(const QString &label) {
    const Machine *target = machine(label);
    auto watch = m_machineWatch.find(label);
    if (!target || watch == m_machineWatch.end() || watch->listing || m_ssh.isEmpty())
        return;
    watch->listing = true;
    const QString script = findRemoteHerdr
        + QStringLiteral(R"("$h" workspace list && echo && echo @@drover@@ && "$h" agent list && echo && echo @@drover@@ && printf '%s\n' "$HOME")");
    run(m_ssh, sshArguments(*target) << script, [this, label](int code, const QByteArray &out, const QByteArray &err) {
        auto watch = m_machineWatch.find(label);
        if (watch == m_machineWatch.end())
            return;
        watch->listing = false;
        QString error = commandError(out, err, code);
        QList<Agent> agents;
        if (error.isEmpty())
            agents = parseRemoteListing(out, label, &error);
        if (!error.isEmpty()) {
            if (++watch->failures >= 2) {
                watch->timer->setInterval(15000);
                if (m_remote.remove(label)) {
                    showAgents();
                    QList<Agent> all = m_listed;
                    for (const auto &m : std::as_const(m_machines))
                        all += m_remote.value(m.label);
                    emit listed(all);
                }
            }
            return;
        }
        watch->failures = 0;
        watch->timer->setInterval(2000);
        if (!m_remote.contains(label) || m_remote.value(label) != agents) {
            m_remote.insert(label, agents);
            showAgents();
            QList<Agent> all = m_listed;
            for (const auto &m : std::as_const(m_machines))
                all += m_remote.value(m.label);
            emit listed(all);
        }
    }, 8000);
}

QString Backend::transcripts() const {
    const QString machine = selectedMachine();
    return machine.isEmpty() ? QString() : m_mirrorRoot + '/' + machine + "/projects";
}

void Backend::setMirroring(bool on) {
    if (on == m_mirroring)
        return;
    m_mirroring = on;
    emit mirroringChanged();
    if (on) {
        m_mirrorTimer.start();
        syncTranscript();
    } else {
        m_mirrorTimer.stop();
    }
}

// The overview reads a transcript on another machine from a copy here: its
// last few megabytes at first, then what is added, a second after it is.
// A transcript that shrank (rewritten) is copied afresh.
void Backend::syncTranscript() {
    static const QRegularExpression valid("^[A-Za-z0-9_-]+$");
    const int row = selectedIndex();
    if (!m_mirroring || m_mirrorBusy || row < 0 || m_ssh.isEmpty())
        return;
    const Agent agent = m_model.agents().at(row);
    const Machine *target = machine(agent.machine);
    if (!target || agent.kind != QLatin1String("claude") || !valid.match(agent.sessionId).hasMatch())
        return;
    const QString key = agent.machine + '/' + agent.sessionId;
    if (key != m_mirrorKey) {
        m_mirrorKey = key;
        m_mirrorOffset = -1;
        m_mirrorPath.clear();
    }
    constexpr qint64 tail = 4 * 1024 * 1024, chunk = 4 * 1024 * 1024;
    const QString script =
        QStringLiteral(R"sh(f=$(ls -t "$HOME"/.claude/projects/*/%1.jsonl 2>/dev/null | head -n 1); [ -n "$f" ] || exit 3; )sh"
                       R"sh(s=$(wc -c < "$f"); o=%2; if [ "$o" -lt 0 ] || [ "$o" -gt "$s" ]; then o=$((s > %3 ? s - %3 : 0)); fi; )sh"
                       R"sh(printf '%s %s %s\n' "$s" "$o" "$(basename "$(dirname "$f")")"; tail -c +$((o + 1)) "$f" | head -c %4)sh")
            .arg(agent.sessionId)
            .arg(m_mirrorOffset)
            .arg(tail)
            .arg(chunk);
    m_mirrorBusy = true;
    const QString root = m_mirrorRoot + '/' + agent.machine + "/projects";
    const QString session = agent.sessionId;
    run(m_ssh, sshArguments(*target) << script, [this, key, root, session](int code, const QByteArray &out, const QByteArray &) {
        m_mirrorBusy = false;
        if (key != m_mirrorKey || code != 0)
            return;
        const qsizetype newline = out.indexOf('\n');
        const QStringList head = QString::fromUtf8(out.left(qMax<qsizetype>(newline, 0))).split(' ');
        static const QRegularExpression project("^[A-Za-z0-9_.-]+$");
        if (newline < 0 || head.size() != 3 || !project.match(head.at(2)).hasMatch() || head.at(2).startsWith('.'))
            return;
        const qint64 size = head.at(0).toLongLong(), start = head.at(1).toLongLong();
        QByteArray data = out.mid(newline + 1);
        const qint64 received = data.size();
        const QString path = root + '/' + head.at(2) + '/' + session + ".jsonl";
        const bool fresh = m_mirrorOffset < 0 || start != m_mirrorOffset || path != m_mirrorPath;
        if (fresh) {
            // The tail starts in the middle of a line, which goes.
            if (start > 0) {
                const qsizetype first = data.indexOf('\n');
                data = first < 0 ? QByteArray() : data.mid(first + 1);
            }
            QFile::remove(path);
            QDir().mkpath(QFileInfo(path).absolutePath());
            // Copies nobody looked at for a week go.
            const QDateTime weekAgo = QDateTime::currentDateTime().addDays(-7);
            QDirIterator old(root, {"*.jsonl"}, QDir::Files, QDirIterator::Subdirectories);
            while (old.hasNext())
                if (old.nextFileInfo().lastModified() < weekAgo)
                    QFile::remove(old.filePath());
        }
        QFile file(path);
        if (!file.open(fresh ? QIODevice::WriteOnly | QIODevice::Truncate : QIODevice::Append) || file.write(data) != data.size())
            return;
        m_mirrorPath = path;
        m_mirrorOffset = start + received;
        // An overview that read an older copy reads this one from the start.
        if (fresh)
            emit transcriptCopied();
        if (m_mirrorOffset < size)
            QTimer::singleShot(0, this, &Backend::syncTranscript);
    }, 20000);
}

// herdr reports failures as {"error": {"code", "message"}} on stdout or
// stderr, depending on the command.
static QJsonObject errorObject(const QByteArray &out, const QByteArray &err) {
    for (const auto &stream : {out, err}) {
        const auto error = QJsonDocument::fromJson(stream.trimmed()).object().value("error").toObject();
        if (!error.isEmpty())
            return error;
    }
    return {};
}

QString Backend::errorCode(const QByteArray &out, const QByteArray &err) {
    return errorObject(out, err).value("code").toString();
}

QString Backend::commandError(const QByteArray &out, const QByteArray &err, int code) {
    if (code == TimedOut)
        return tr("no answer within a few seconds.");
    const auto error = errorObject(out, err);
    if (!error.isEmpty())
        return error.value("message").toString(error.value("code").toString());
    if (code == 0)
        return {};
    const QString message = QString::fromUtf8(err).trimmed().section('\n', 0, 0);
    return message.isEmpty() ? tr("exited with code %1.").arg(code) : message;
}

void Backend::refresh() {
    const QString program = herdr();
    if (program.isEmpty()) {
        setError(tr("herdr is not installed."));
        return;
    }
    // One listing at a time; a change meanwhile asks for another after it.
    if (m_listing) {
        m_listAgain = true;
        return;
    }
    m_listing = true;
    m_listAgain = false;

    // Workspace labels first, so each agent says which workspace it lives in.
    run(program, {"workspace", "list"}, [this, program](int code, const QByteArray &out, const QByteArray &) {
        if (code == 0)
            m_workspaces = parseWorkspaces(out);
        run(program, {"agent", "list"}, [this](int code, const QByteArray &out, const QByteArray &err) {
            m_listing = false;
            if (m_listAgain)
                QTimer::singleShot(0, this, &Backend::refresh);
            QString error = commandError(out, err, code);
            QList<Agent> agents;
            if (error.isEmpty())
                agents = parseAgents(out, m_workspaces, QDir::homePath(), &error);
            // A failed poll keeps the last list and selection and only says
            // so; a one-off hiccup must not clear the panel or move a draft
            // to another agent.
            if (!error.isEmpty()) {
                setError(tr("herdr: %1").arg(error));
                return;
            }
            setError({});
            applyAgents(agents);
            updateWorkspaceList();
            nameStartedAgents(agents);
        });
    });
}

bool Backend::promptIsEmpty(const QByteArray &screen) {
    // The screen with its colors: an empty prompt may show a hint in dim
    // text (Try "…"), which isn't a draft.
    static const QRegularExpression dim(R"(\x1b\[2m.*?(?=\x1b\[(?:0|22)?m|$))");
    static const QRegularExpression escape(R"(\x1b\[[0-9;?]*[A-Za-z])");
    const QStringList lines = QString::fromUtf8(screen).split('\n');
    for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
        QString plain = *it;
        plain.remove(escape);
        if (!plain.trimmed().startsWith(QChar(0x276F)))  // ❯, Claude's prompt
            continue;
        QString line = *it;
        line.remove(dim);
        line.remove(escape);
        line.remove(QChar(0x276F));
        line.remove(QChar(0x00A0));
        line.remove('\r');
        return line.trimmed().isEmpty();
    }
    return false;
}

QString Backend::saveClipboardImage(const QString &folder) {
    const QMimeData *data = QGuiApplication::clipboard()->mimeData();
    // Text first: apps that offer both mean the text.
    if (!data || !data->hasImage() || data->hasText())
        return {};
    const QImage image = qvariant_cast<QImage>(data->imageData());
    if (image.isNull())
        return {};
    const QString directory = folder.isEmpty()
        ? QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + "/drover/pasted" : folder;
    QDir().mkpath(directory);
    // Pictures pasted a week ago have been read by now.
    const QDateTime weekAgo = QDateTime::currentDateTime().addDays(-7);
    for (const QFileInfo &old : QDir(directory).entryInfoList({"*.png"}, QDir::Files))
        if (old.lastModified() < weekAgo)
            QFile::remove(old.absoluteFilePath());
    const QString path = directory + '/' + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss-zzz") + ".png";
    return image.save(path, "PNG") ? path : QString();
}

void Backend::copyText(const QString &text) {
    QGuiApplication::clipboard()->setText(text);
}

bool Backend::promptHasDraft(const QByteArray &screen) {
    static const QRegularExpression escape(R"(\x1b\[[0-9;?]*[A-Za-z])");
    bool input = false;
    for (QString line : QString::fromUtf8(screen).split('\n'))
        input = input || line.remove(escape).trimmed().startsWith(QChar(0x276F));
    return input && !promptIsEmpty(screen);
}

void Backend::sendPrompt(const QString &pane, const QString &text) {
    const QString program = herdr();
    const int row = m_model.indexOf(pane);
    if (program.isEmpty() || text.trimmed().isEmpty() || row < 0 || !m_busy.isEmpty())
        return;
    const Agent &agent = m_model.agents().at(row);
    const QString title = agent.title, machine = agent.machine, raw = agent.pane;
    if (agent.status == QLatin1String("blocked")) {
        setNotice(tr("%1 is asking you something, so answer it first.").arg(title), true);
        emit promptSent(pane, false);
        return;
    }
    setBusy(QStringLiteral("prompt"));
    runHerdr(machine, {"pane", "read", raw, "--source", "visible", "--format", "ansi"},
        [this, machine, raw, pane, text, title](int code, const QByteArray &out, const QByteArray &err) {
            if (code != 0) {
                setBusy(QString());
                setNotice(tr("Couldn't send it to %1: %2").arg(title, commandError(out, err, code)), true);
                emit promptSent(pane, false);
                return;
            }
            // Sending after a draft would send the two together.
            if (promptHasDraft(out)) {
                setBusy(QString());
                setNotice(tr("%1 has unsent text in its prompt, so send it there.").arg(title), true);
                emit promptSent(pane, false);
                return;
            }
            runHerdr(machine, {"agent", "prompt", raw, text},
                [this, pane, title](int code, const QByteArray &out, const QByteArray &err) {
                    setBusy(QString());
                    if (code != 0) {
                        const bool asking = errorCode(out, err) == QLatin1String("agent_blocked");
                        setNotice(asking ? tr("%1 is asking you something, so answer it first.").arg(title)
                                         : tr("Couldn't send it to %1: %2").arg(title, commandError(out, err, code)), true);
                        emit promptSent(pane, false);
                        return;
                    }
                    emit promptSent(pane, true);
                });
        });
}

void Backend::readPane(const QString &pane) {
    const int row = m_model.indexOf(pane);
    if (row < 0) {
        emit paneRead(pane, {});
        return;
    }
    const Agent &agent = m_model.agents().at(row);
    if (agent.machine.isEmpty() && herdr().isEmpty()) {
        emit paneRead(pane, {});
        return;
    }
    runHerdr(agent.machine, {"pane", "read", agent.pane, "--source", "visible", "--format", "text"},
        [this, pane](int code, const QByteArray &out, const QByteArray &) {
            emit paneRead(pane, code == 0 ? QString::fromUtf8(out) : QString());
        });
}

void Backend::answerTerminal(const QString &pane, const QString &text) {
    const int row = m_model.indexOf(pane);
    if (row < 0)
        return;
    const Agent agent = m_model.agents().at(row);
    if (agent.machine.isEmpty() && herdr().isEmpty())
        return;
    const QString title = agent.title, machine = agent.machine, raw = agent.pane;
    const auto sendEnter = [this, machine, raw, title] {
        runHerdr(machine, {"pane", "send-keys", raw, "enter"},
            [this, title](int code, const QByteArray &out, const QByteArray &err) {
                if (code != 0)
                    setNotice(tr("Couldn't answer %1: %2").arg(title, commandError(out, err, code)), true);
            });
    };
    if (text.isEmpty()) {
        sendEnter();
        return;
    }
    runHerdr(machine, {"pane", "send-text", raw, text},
        [this, title, sendEnter](int code, const QByteArray &out, const QByteArray &err) {
            if (code != 0) {
                setNotice(tr("Couldn't answer %1: %2").arg(title, commandError(out, err, code)), true);
                return;
            }
            sendEnter();
        });
}

void Backend::typeInto(const QString &pane, const QString &session, const QString &text) {
    const QString program = herdr();
    if (program.isEmpty() || text.isEmpty())
        return;
    // Listed again right now: a pane that went back to a shell would run
    // the answer as a command.
    run(program, {"agent", "list"}, [this, program, pane, session, text](int code, const QByteArray &out,
                                                                        const QByteArray &err) {
        QString error = commandError(out, err, code);
        QList<Agent> agents;
        if (error.isEmpty())
            agents = parseAgents(out, m_workspaces, QDir::homePath(), &error);
        const auto agent = std::find_if(agents.cbegin(), agents.cend(), [&](const Agent &a) { return a.paneId == pane; });
        const bool sessionMismatch = !session.isEmpty() && (agent == agents.cend() || agent->sessionId != session);
        if (!error.isEmpty() || agent == agents.cend() || sessionMismatch) {
            setNotice(tr("The agent that asked has gone, so the answer wasn't sent."), true);
            return;
        }
        const QString title = agent->title;
        const QString kind = agent->kind;
        if (agent->status != "idle" && agent->status != "done") {
            setNotice(tr("%1 is busy again, so the answer wasn't sent.").arg(title), true);
            emit answerInPanel(pane);
            return;
        }
        run(program, {"pane", "read", pane, "--source", "visible", "--format", "ansi"},
            [this, program, pane, text, title, kind](int code, const QByteArray &out, const QByteArray &) {
                // Typing after a draft would send the two together. Claude's
                // prompt is checked strictly; other agents use different glyphs.
                const bool blocked = code != 0 || (kind == QLatin1String("claude") ? !promptIsEmpty(out) : promptHasDraft(out));
                if (blocked) {
                    setNotice(tr("%1 has unsent text in its prompt, so answer it there.").arg(title), true);
                    emit answerInPanel(pane);
                    return;
                }
                run(program, {"pane", "send-text", pane, text},
                    [this, program, pane, title](int code, const QByteArray &out, const QByteArray &err) {
                        if (code != 0) {
                            setNotice(tr("Couldn't answer %1: %2").arg(title, commandError(out, err, code)), true);
                            return;
                        }
                        run(program, {"pane", "send-keys", pane, "enter"},
                            [this, title](int code, const QByteArray &out, const QByteArray &err) {
                                if (code != 0)
                                    setNotice(tr("Couldn't answer %1: %2").arg(title, commandError(out, err, code)), true);
                            });
                    });
            });
    });
}

void Backend::setAsking(const QSet<QString> &panes) {
    if (panes == m_asking)
        return;
    m_asking = panes;
    applyAgents(m_listed);
}

void Backend::applyAgents(const QList<Agent> &listedAgents) {
    m_listed = listedAgents;
    QList<Agent> all = m_listed;
    for (const auto &machine : std::as_const(m_machines))
        all += m_remote.value(machine.label);
    emit listed(all);
    showAgents();
}

void Backend::showAgents() {
    // An agent whose question waits in drover asks you, whatever herdr sees
    // (Claude shows no dialog while drover holds the question).
    QList<Agent> agents = m_listed;
    for (auto &agent : agents)
        if (m_asking.contains(agent.paneId))
            agent.status = QStringLiteral("blocked");
    for (const auto &machine : std::as_const(m_machines))
        agents += m_remote.value(machine.label);
    const QString before = selectedTitle() + '\n' + selectedStatus() + '\n' + QString::number(selectedIndex()) + '\n'
                           + selectedKind() + '\n' + selectedSession();
    // An agent counts as ended once it has been missing for three seconds,
    // so a moment herdr doesn't see it never closes its editor.
    const auto listed = [&](const QString &paneId) {
        return std::any_of(agents.begin(), agents.end(), [&](const Agent &a) { return a.paneId == paneId; });
    };
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const auto &agent : m_model.agents()) {
        if (!listed(agent.paneId))
            m_vanished.insert(agent.paneId, {agent, now});
    }
    QList<Agent> gone;
    for (auto it = m_vanished.begin(); it != m_vanished.end();) {
        if (listed(it.key())) {
            it = m_vanished.erase(it);
        } else if (now - it->second >= 2900) {
            gone << it->first;
            it = m_vanished.erase(it);
        } else {
            ++it;
        }
    }
    m_shown = agents;
    agents = ordered(agents, m_order);
    m_model.setAgents(agents);
    // Editors and shells beside agents are only ever opened here.
    gone.erase(std::remove_if(gone.begin(), gone.end(), [](const Agent &a) { return !a.machine.isEmpty(); }), gone.end());
    if (!gone.isEmpty())
        closeEditorsOf(gone);
    // Missing agents are looked at again once their time is up.
    if (!m_vanished.isEmpty() && !m_vanishCheck.isActive())
        m_vanishCheck.start();
    watchEvents();

    QHash<QString, int> counts;
    for (const auto &agent : agents)
        ++counts[agent.status];
    if (counts != m_counts) {
        m_counts = counts;
        emit countsChanged();
    }

    if (!m_selected.isEmpty() && m_model.indexOf(m_selected) < 0) {
        // The agent's pane closed. Select nothing rather than another agent,
        // which would receive whatever is in the message box.
        m_selected.clear();
        m_selectionLost = true;
        emit selectedChanged();
        emit selectedInfoChanged();
        return;
    }
    // An agent the picker just started is selected as soon as it shows up.
    if (!m_pendingSelect.isEmpty() && m_model.indexOf(m_pendingSelect) >= 0) {
        select(m_pendingSelect);
        m_pendingSelect.clear();
        return;
    }
    // At start, the first agent is picked for you.
    if (m_selected.isEmpty() && !m_selectionLost && !agents.isEmpty()) {
        select(agents.first().paneId);
        return;
    }
    if (before != selectedTitle() + '\n' + selectedStatus() + '\n' + QString::number(selectedIndex()) + '\n'
                           + selectedKind() + '\n' + selectedSession())
        emit selectedInfoChanged();
}

void Backend::select(const QString &paneId) {
    if (paneId == m_selected)
        return;
    m_selected = paneId;
    m_selectionLost = false;
    emit selectedChanged();
    emit selectedInfoChanged();
}

QList<Agent> Backend::ordered(const QList<Agent> &agents, const QStringList &order) {
    if (order.isEmpty())
        return agents;
    QList<Agent> result = agents;
    // Stable: agents the order doesn't know keep herdr's order, after the rest.
    std::stable_sort(result.begin(), result.end(), [&](const Agent &a, const Agent &b) {
        const qsizetype ia = order.indexOf(a.paneId), ib = order.indexOf(b.paneId);
        return (ia < 0 ? order.size() : ia) < (ib < 0 ? order.size() : ib);
    });
    return result;
}

void Backend::setOrderFile(const QString &path) {
    m_orderFile = path;
    m_order.clear();
    QFile file(path);
    if (file.open(QIODevice::ReadOnly))
        m_order = QString::fromUtf8(file.readAll()).split('\n', Qt::SkipEmptyParts);
}

void Backend::moveAgent(const QString &paneId, int to) {
    QStringList ids;
    for (const auto &agent : m_model.agents())
        ids << agent.paneId;
    const qsizetype from = ids.indexOf(paneId);
    if (from < 0 || ids.isEmpty())
        return;
    to = qBound(0, to, int(ids.size()) - 1);
    if (to == from)
        return;
    ids.move(from, to);
    // Agents missing for a moment keep their place after the shown ones; a
    // long-gone pane id is dropped once the list grows long.
    for (const QString &id : std::as_const(m_order))
        if (!ids.contains(id))
            ids << id;
    m_order = ids.mid(0, 200);
    if (!m_orderFile.isEmpty()) {
        QDir().mkpath(QFileInfo(m_orderFile).absolutePath());
        QSaveFile file(m_orderFile);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(m_order.join('\n').toUtf8() + '\n');
            file.commit();
        }
    }
    m_model.setAgents(ordered(m_shown, m_order));
    emit selectedInfoChanged();
}

void Backend::selectNext(int step) {
    const int count = m_model.count();
    if (count == 0)
        return;
    const int row = selectedIndex();
    select(m_model.agents().at(qBound(0, row < 0 ? 0 : row + step, count - 1)).paneId);
}

void Backend::jump() {
    // herdr can't be told which machine its window shows.
    if (!m_busy.isEmpty() || m_selected.isEmpty() || !selectedMachine().isEmpty())
        return;
    const QString program = herdr();
    if (program.isEmpty()) {
        setNotice(tr("herdr is not installed."), true);
        return;
    }
    setBusy("open");
    run(program, {"agent", "focus", m_selected}, [this](int code, const QByteArray &out, const QByteArray &err) {
        const QString error = commandError(out, err, code);
        if (!error.isEmpty()) {
            setBusy({});
            setNotice(tr("Couldn't open the agent: %1").arg(error), true);
            return;
        }
        raiseHerdr();
    });
}

// herdr now shows the agent; bring its window forward, wherever it is. Any
// failure keeps the panel open and says what went wrong.
void Backend::raiseHerdr() {
    const QString program = hyprctl();
    if (program.isEmpty()) {
        setBusy({});
        setNotice(tr("herdr shows the agent, but hyprctl isn't available to bring its window forward."), true);
        return;
    }
    run(program, {"clients", "-j"}, [this, program](int code, const QByteArray &out, const QByteArray &err) {
        const QString error = commandError(out, err, code);
        if (!error.isEmpty()) {
            setBusy({});
            setNotice(tr("Couldn't find the herdr window: hyprctl %1").arg(error), true);
            return;
        }
        QString address;
        for (const auto &value : QJsonDocument::fromJson(out).array()) {
            const auto client = value.toObject();
            if (client.value("class").toString().contains("herdr", Qt::CaseInsensitive)) {
                address = client.value("address").toString();
                break;
            }
        }
        if (address.isEmpty()) {
            setBusy({});
            setNotice(tr("No herdr window is open."), true);
            return;
        }
        run(program, {"dispatch", "focuswindow", "address:" + address},
            [this](int code, const QByteArray &out, const QByteArray &err) {
                setBusy({});
                const QString error = commandError(out, err, code);
                // hyprctl dispatch prints "ok" on success and the reason otherwise.
                const QString reply = QString::fromUtf8(out).trimmed();
                if (!error.isEmpty() || (!reply.isEmpty() && reply != "ok")) {
                    setNotice(tr("Couldn't bring herdr forward: %1").arg(error.isEmpty() ? reply : error), true);
                    return;
                }
                emit jumped();
            });
    });
}

void Backend::updateWorkspaceList() {
    QHash<QString, int> agents;
    for (const auto &agent : m_model.agents())
        if (agent.machine.isEmpty())
            ++agents[agent.workspaceId];
    QList<QPair<QString, QString>> sorted;
    for (auto it = m_workspaces.begin(); it != m_workspaces.end(); ++it)
        sorted.append({it.value(), it.key()});
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) {
        return QString::compare(a.first, b.first, Qt::CaseInsensitive) < 0;
    });
    QVariantList list;
    for (const auto &[label, id] : sorted)
        list.append(QVariantMap{{"id", id}, {"label", label}, {"agents", agents.value(id)}});
    if (list != m_workspaceList) {
        m_workspaceList = list;
        emit workspacesChanged();
    }
}

void Backend::setAgentKind(const QString &kind) {
    m_agentKind = kind;
    if (!kind.isEmpty()) {
        QStringList next = m_agentKinds;
        next.removeAll(kind);
        next.prepend(kind);
        setAgentKinds(next);
    }
}

void Backend::setAgentKinds(const QStringList &kinds) {
    QStringList clean;
    for (const QString &k : kinds) {
        const QString t = k.trimmed();
        if (!t.isEmpty() && !clean.contains(t))
            clean << t;
    }
    if (clean.isEmpty() && !m_agentKind.isEmpty())
        clean << m_agentKind;
    if (clean == m_agentKinds)
        return;
    m_agentKinds = clean;
    emit agentKindsChanged();
}

QString Backend::readAgentKind(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*agent\s*=\s*"?([a-z0-9_-]+)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1);
    }
    return QStringLiteral("claude");
}

QStringList Backend::readAgentKinds(const QString &configFile) {
    QFile file(configFile);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    static const QRegularExpression line(R"re(^\s*agents\s*=\s*"?([a-z0-9_,\s-]+)"?\s*$)re",
                                         QRegularExpression::MultilineOption);
    const auto match = line.match(QString::fromUtf8(file.readAll()));
    if (!match.hasMatch())
        return {};
    QStringList list;
    for (const QString &part : match.captured(1).split(QRegularExpression(R"([,\s]+)"), Qt::SkipEmptyParts)) {
        if (!list.contains(part))
            list << part;
    }
    return list;
}

QStringList Backend::discoverAgentKinds(const QString &preferred) {
    static const QStringList known{
        "claude", "codex", "agy", "opencode", "pi", "gemini", "cursor", "copilot",
        "devin", "cline", "omp", "mastracode", "kimi", "kiro", "droid", "amp",
        "grok", "hermes", "kilo", "qodercli", "qwen", "letta", "maki", "muse"
    };
    QStringList found;
    if (!preferred.isEmpty())
        found << preferred;
    for (const QString &kind : known) {
        if (!found.contains(kind) && !QStandardPaths::findExecutable(kind).isEmpty())
            found << kind;
    }
    return found;
}

QString Backend::readIndicator(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*indicator\s*=\s*"?(dots|bars|sheep)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1);
    }
    return QStringLiteral("bars");
}

void Backend::setIndicator(const QString &style) {
    const QString known = style == "dots" || style == "sheep" ? style : QStringLiteral("bars");
    if (known == m_indicator)
        return;
    m_indicator = known;
    emit indicatorChanged();
}

QString Backend::readEditor(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*editor\s*=\s*"?([A-Za-z0-9_.-]+)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1);
    }
    return QStringLiteral("fresh");
}

void Backend::editorClosed() {
    if (!m_editing && m_editorTerminal.isEmpty())
        return;
    m_editing = false;
    m_editorPane.clear();
    m_editorTerminal.clear();
    emit editorChanged();
    // Its terminal stays in herdr; it is found again with the next editor.
    shellClosed();
}

void Backend::shellClosed() {
    if (!m_shellShown && m_shellTerminal.isEmpty())
        return;
    m_shellShown = false;
    m_shellPane.clear();
    m_shellTerminal.clear();
    emit shellChanged();
}

// The pane labelled `label` in the selected agent's tab, looked up each time,
// so it survives a drover restart and is gone once it closes. A tab without
// one gets it: `from` (the agent's pane, or the editor's) is split in the
// agent's folder, and `command` runs in the new pane. `found` gets its pane
// and terminal, unless another agent was picked meanwhile.
void Backend::openBeside(const QString &label, const QString &from, const QString &direction, const QString &command,
                         const std::function<void(const QString &, const QString &)> &found) {
    const int row = selectedIndex();
    if (row < 0 || !m_busy.isEmpty())
        return;
    const QString program = herdr();
    if (program.isEmpty()) {
        setNotice(tr("herdr is not installed."), true);
        return;
    }
    const Agent agent = m_model.agents().at(row);
    if (!agent.machine.isEmpty())
        return;
    const auto failed = [this, label](const QString &error) {
        setBusy({});
        setNotice((label == "editor" ? tr("Couldn't open the editor: %1") : tr("Couldn't open the terminal: %1")).arg(error), true);
    };
    const auto done = [this, agent, found](const QString &paneId, const QString &terminalId) {
        setBusy({});
        if (m_selected == agent.paneId)
            found(paneId, terminalId);
    };
    setBusy(label);
    run(program, {"pane", "list"}, [=, this](int code, const QByteArray &out, const QByteArray &err) {
        if (m_selected != agent.paneId) {
            setBusy({});
            return;
        }
        const QString error = commandError(out, err, code);
        if (!error.isEmpty())
            return failed(error);
        const QJsonArray panes = QJsonDocument::fromJson(out).object().value("result").toObject().value("panes").toArray();
        QString tab = agent.tabId, cwd;
        for (const auto &value : panes) {
            const auto pane = value.toObject();
            if (pane.value("pane_id").toString() == agent.paneId) {
                tab = pane.value("tab_id").toString();
                cwd = pane.value("cwd").toString();
            }
        }
        for (const auto &value : panes) {
            const auto pane = value.toObject();
            if (!tab.isEmpty() && pane.value("tab_id").toString() == tab && pane.value("label").toString() == label
                && pane.value("pane_id").toString() != agent.paneId)
                return done(pane.value("pane_id").toString(), pane.value("terminal_id").toString());
        }
        if (cwd.isEmpty())
            cwd = agent.cwd.startsWith('~') ? QDir::homePath() + agent.cwd.mid(1) : agent.cwd;
        run(program, {"pane", "split", from, "--direction", direction, "--cwd", cwd, "--no-focus"},
            [=, this](int code, const QByteArray &out, const QByteArray &err) {
                const QString error = commandError(out, err, code);
                const auto pane = QJsonDocument::fromJson(out).object().value("result").toObject().value("pane").toObject();
                const QString paneId = pane.value("pane_id").toString();
                if (!error.isEmpty() || paneId.isEmpty())
                    return failed(error.isEmpty() ? tr("herdr gave no pane.") : error);
                const QString terminalId = pane.value("terminal_id").toString();
                run(program, {"pane", "rename", paneId, label}, [](int, const QByteArray &, const QByteArray &) {});
                if (command.isEmpty())
                    return done(paneId, terminalId);
                run(program, {"pane", "run", paneId, command},
                    [=, this](int code, const QByteArray &out, const QByteArray &err) {
                        const QString error = commandError(out, err, code);
                        if (!error.isEmpty())
                            return failed(error);
                        done(paneId, terminalId);
                    });
            });
    });
}

// The editor goes right of the agent, exec'd, so its pane closes when it quits.
void Backend::toggleEditor() {
    if (m_editing || !m_editorTerminal.isEmpty()) {
        // Still attached from before: back and forth at once.
        m_editing = !m_editing;
        emit editorChanged();
        return;
    }
    if (m_selected.isEmpty() || !selectedMachine().isEmpty())
        return;
    if (QStandardPaths::findExecutable(m_editor).isEmpty()) {
        setNotice(tr("%1 is not installed.").arg(m_editor), true);
        return;
    }
    openBeside("editor", m_selected, "right", "exec " + m_editor, [this](const QString &pane, const QString &terminal) {
        m_editorPane = pane;
        m_editorTerminal = terminal;
        m_editing = true;
        emit editorChanged();
    });
}

// The terminal goes below the editor, the full width of the editor's side.
void Backend::toggleShell() {
    if (!m_editing)
        return;
    if (m_shellShown || !m_shellTerminal.isEmpty()) {
        m_shellShown = !m_shellShown;
        emit shellChanged();
        return;
    }
    openBeside("shell", m_editorPane, "down", QString(), [this](const QString &pane, const QString &terminal) {
        m_shellPane = pane;
        m_shellTerminal = terminal;
        m_shellShown = true;
        emit shellChanged();
    });
}

void Backend::closeShell() {
    if (m_shellPane.isEmpty())
        return;
    if (const QString program = herdr(); !program.isEmpty())
        run(program, {"pane", "close", m_shellPane}, [](int, const QByteArray &, const QByteArray &) {});
    shellClosed();
}

// An agent that ended takes its tab along, when its workspace has another
// one: nothing is left there but the shell it ran in (herdr names no agent
// there), an editor or a shell beside it. In the workspace's only tab, which
// keeps the workspace open, the panes labelled "editor" and "shell" close,
// and so does the agent's own pane if only a shell is left in it. A tab where
// another agent works stays as it is.
void Backend::closeEditorsOf(const QList<Agent> &gone) {
    const QString program = herdr();
    if (program.isEmpty())
        return;
    run(program, {"pane", "list"}, [this, program, gone](int code, const QByteArray &out, const QByteArray &err) {
        if (!commandError(out, err, code).isEmpty())
            return;
        const QJsonArray panes = QJsonDocument::fromJson(out).object().value("result").toObject().value("panes").toArray();
        for (const auto &agent : gone) {
            QJsonObject own, editor;
            QStringList shells;
            bool otherAgent = false;
            for (const auto &value : panes) {
                const auto pane = value.toObject();
                if (pane.value("pane_id").toString() == agent.paneId)
                    own = pane;
            }
            const QString tab = !own.isEmpty() ? own.value("tab_id").toString() : agent.tabId;
            for (const auto &value : panes) {
                const auto pane = value.toObject();
                if (tab.isEmpty() || pane.value("tab_id").toString() != tab || pane.value("pane_id").toString() == agent.paneId)
                    continue;
                if (!pane.value("agent").toString().isEmpty())
                    otherAgent = true;
                if (pane.value("label").toString() == "editor")
                    editor = pane;
                else if (pane.value("label").toString() == "shell")
                    shells << pane.value("pane_id").toString();
            }
            // Another agent still works in this tab: it stays.
            if (otherAgent)
                continue;
            const auto workspaceOf = [](const QJsonObject &pane) {
                const QString id = pane.value("workspace_id").toString();
                return !id.isEmpty() ? id : pane.value("tab_id").toString().section(':', 0, 0);
            };
            const QString workspace = tab.section(':', 0, 0);
            QSet<QString> tabs;
            for (const auto &value : panes)
                if (workspaceOf(value.toObject()) == workspace)
                    tabs.insert(value.toObject().value("tab_id").toString());
            const bool shellOnly = own.isEmpty() || own.value("agent").toString().isEmpty();
            if (!tab.isEmpty() && tabs.contains(tab) && tabs.size() > 1 && shellOnly) {
                run(program, {"tab", "close", tab}, [](int, const QByteArray &, const QByteArray &) {});
                continue;
            }
            if (editor.isEmpty())
                continue;
            for (const QString &shell : shells)
                run(program, {"pane", "close", shell}, [](int, const QByteArray &, const QByteArray &) {});
            run(program, {"pane", "close", editor.value("pane_id").toString()}, [](int, const QByteArray &, const QByteArray &) {});
            if (!own.isEmpty() && own.value("agent").toString().isEmpty())
                run(program, {"pane", "close", agent.paneId}, [](int, const QByteArray &, const QByteArray &) {});
        }
    });
}

// One connection to herdr's socket at a time, subscribed to the agents'
// states and to panes, tabs and workspaces coming and going; any event
// lists the agents again at once (bursts make one listing). Another set of
// agents gets a new subscription, which replaces the old once it runs. A lost
// connection falls back to the one-second poll and tries again.
void Backend::watchEvents() {
    if (m_socketPath.isEmpty())
        return;
    QStringList panes;
    for (const auto &agent : m_model.agents())
        if (agent.machine.isEmpty())
            panes << agent.pane;
    panes.sort();
    if (m_events && panes == m_watched)
        return;
    m_watched = panes;

    QJsonArray subscriptions;
    for (const char *type : {"pane.created", "pane.closed", "pane.exited", "pane.agent_detected", "tab.created",
                             "tab.closed", "tab.renamed", "workspace.created", "workspace.closed", "workspace.renamed"})
        subscriptions.append(QJsonObject{{"type", type}});
    for (const QString &pane : panes)
        subscriptions.append(QJsonObject{{"type", "pane.agent_status_changed"}, {"pane_id", pane}});
    const QByteArray request = QJsonDocument(QJsonObject{{"id", "drover:events"}, {"method", "events.subscribe"},
                                                         {"params", QJsonObject{{"subscriptions", subscriptions}}}})
                                   .toJson(QJsonDocument::Compact) + '\n';

    QPointer<QLocalSocket> previous = m_events;
    auto *socket = new QLocalSocket(this);
    m_events = socket;
    connect(socket, &QLocalSocket::connected, socket, [socket, request] { socket->write(request); });
    connect(socket, &QLocalSocket::readyRead, this, [this, socket, previous] {
        while (socket->canReadLine()) {
            const QJsonObject message = QJsonDocument::fromJson(socket->readLine()).object();
            if (message.contains("event")) {
                m_eventRefresh.start();
            } else if (message.value("result").toObject().value("type").toString() == "subscription_started") {
                if (previous && previous != socket) {
                    previous->disconnect(this);
                    previous->abort();
                    previous->deleteLater();
                }
                m_poll.setInterval(5000);
                m_eventRefresh.start();
            }
        }
    });
    const auto lost = [this, socket] {
        if (m_events == socket) {
            m_events = nullptr;
            m_watched.clear();
            m_poll.setInterval(1000);
            QTimer::singleShot(2000, this, &Backend::watchEvents);
        }
        socket->deleteLater();
    };
    connect(socket, &QLocalSocket::errorOccurred, this, lost);
    connect(socket, &QLocalSocket::disconnected, this, lost);
    socket->connectToServer(m_socketPath);
}

QString Backend::readCloseAction(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*close_action\s*=\s*"?([A-Za-z0-9_.-]+\.[A-Za-z0-9_-]+)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1);
    }
    return {};
}

QString Backend::agentName(const QString &label, const QString &suffix) {
    QString slug;
    for (const QChar c : label.toLower()) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            slug += c;
        else if (!slug.isEmpty() && !slug.endsWith('-'))
            slug += '-';
    }
    while (slug.endsWith('-'))
        slug.chop(1);
    if (slug.isEmpty() || !slug.at(0).isLetter())
        slug.prepend("agent-");
    return slug.left(31 - suffix.size() - 1) + '-' + suffix;
}

void Backend::startAgent(const QString &workspaceId, const QString &kind) {
    if (!m_busy.isEmpty() || workspaceId.isEmpty())
        return;
    const QString program = herdr();
    if (program.isEmpty()) {
        setNotice(tr("herdr is not installed."), true);
        return;
    }
    const QString agentKind = kind.trimmed().isEmpty() ? m_agentKind : kind.trimmed();
    const QString label = m_workspaces.value(workspaceId, workspaceId);
    setBusy("start");
    setNotice(tr("Starting %1 in %2…").arg(agentKind, label), false);
    // The new tab opens where the workspace already works.
    run(program, {"pane", "list", "--workspace", workspaceId},
        [this, program, workspaceId, label, agentKind](int, const QByteArray &out, const QByteArray &) {
            QString cwd;
            for (const auto &value : QJsonDocument::fromJson(out).object().value("result").toObject()
                                         .value("panes").toArray()) {
                const auto pane = value.toObject();
                const QString paneCwd = pane.value("foreground_cwd").toString(pane.value("cwd").toString());
                if (cwd.isEmpty() || pane.value("focused").toBool())
                    cwd = paneCwd;
            }
            QStringList arguments{"tab", "create", "--workspace", workspaceId, "--label", agentKind, "--no-focus"};
            if (!cwd.isEmpty())
                arguments << "--cwd" << cwd;
            run(program, arguments, [this, label, agentKind](int code, const QByteArray &out, const QByteArray &err) {
                const QString error = commandError(out, err, code);
                const QString pane = QJsonDocument::fromJson(out).object().value("result").toObject()
                                         .value("root_pane").toObject().value("pane_id").toString();
                if (!error.isEmpty() || pane.isEmpty()) {
                    setBusy({});
                    setNotice(tr("Couldn't open a tab in %1: %2")
                                  .arg(label, error.isEmpty() ? tr("herdr gave no pane.") : error), true);
                    return;
                }
                launchAgent(pane, label, agentKind, 1);
            });
        });
}

QVariantMap Backend::resolveNewWorkspace(const QString &text, const QString &home) {
    QString typed = text.trimmed();
    while (typed.size() > 1 && typed.endsWith('/'))
        typed.chop(1);
    if (typed.isEmpty())
        return {};
    QString path = typed;
    if (path == "~" || path.startsWith("~/"))
        path = home + path.mid(1);
    else if (!QDir::isAbsolutePath(path))
        path = home + '/' + path;
    const QFileInfo info(path);
    const bool isFolder = info.isDir();
    // A typed path to a folder that isn't there yet, in one that is, can be
    // made; anything deeper is more likely a typo.
    const bool isPath = typed.contains('/') || typed.startsWith('~');
    const bool makeFolder = isPath && !info.exists() && QFileInfo(info.absolutePath()).isDir();
    const QString cwd = isFolder || makeFolder ? QDir::cleanPath(info.absoluteFilePath()) : home;
    // A path names the workspace after its last folder; a name is kept as typed.
    QString label = typed.contains('/') || typed == "~" ? QFileInfo(QDir::cleanPath(path)).fileName() : typed;
    if (label.isEmpty())
        label = typed;
    QString folder = cwd;
    if (!home.isEmpty() && (folder == home || folder.startsWith(home + '/')))
        folder = '~' + folder.mid(home.size());
    return {{"label", label}, {"cwd", cwd}, {"folder", folder}, {"found", isFolder}, {"makeFolder", makeFolder}};
}

QVariantMap Backend::newWorkspace(const QString &text) const {
    return resolveNewWorkspace(text, m_home);
}

void Backend::createWorkspace(const QString &text, const QString &folder, const QString &kind) {
    QVariantMap workspace = newWorkspace(text);
    if (!m_busy.isEmpty() || workspace.isEmpty())
        return;
    if (!folder.isEmpty())
        workspace.insert("cwd", folder);
    const QString program = herdr();
    if (program.isEmpty()) {
        setNotice(tr("herdr is not installed."), true);
        return;
    }
    const QString agentKind = kind.trimmed().isEmpty() ? m_agentKind : kind.trimmed();
    const QString label = workspace.value("label").toString();
    if (folder.isEmpty() && workspace.value("makeFolder").toBool()) {
        const QString path = workspace.value("cwd").toString();
        if (!QDir().mkdir(path)) {
            setNotice(tr("Couldn't make the folder %1.").arg(workspace.value("folder").toString()), true);
            return;
        }
    }
    setBusy("start");
    setNotice(tr("Creating %1 and starting %2 there…").arg(label, agentKind), false);
    run(program, {"workspace", "create", "--label", label, "--cwd", workspace.value("cwd").toString(), "--no-focus"},
        [this, label, agentKind](int code, const QByteArray &out, const QByteArray &err) {
            const QString error = commandError(out, err, code);
            // The new workspace's first pane is a shell, ready for the agent.
            const QString pane = QJsonDocument::fromJson(out).object().value("result").toObject()
                                     .value("root_pane").toObject().value("pane_id").toString();
            if (!error.isEmpty() || pane.isEmpty()) {
                setBusy({});
                setNotice(tr("Couldn't create %1: %2")
                              .arg(label, error.isEmpty() ? tr("herdr gave no pane.") : error), true);
                return;
            }
            refresh();
            launchAgent(pane, label, agentKind, 1);
        });
}

void Backend::chooseFolderAndCreate(const QString &text, const QString &kind) {
    const QVariantMap workspace = newWorkspace(text);
    if (!m_busy.isEmpty() || workspace.isEmpty())
        return;
    const QString label = workspace.value("label").toString();
    setBusy("folder");
    emit folderPickerOpened();
    auto done = [this, text, kind](const QString &folder, const QString &error) {
        setBusy({});
        if (!error.isEmpty())
            setNotice(tr("Couldn't open the folder picker: %1").arg(error), true);
        emit folderPickerClosed(!folder.isEmpty(), text);
        if (!folder.isEmpty())
            createWorkspace(text, folder, kind);
    };
    const QString title = tr("Folder for %1").arg(label);
    const QString start = workspace.value("cwd").toString();
    if (m_folderChooser)
        m_folderChooser(start, title, done);
    else if (!m_herdrOverride.isEmpty())
        done({}, tr("no folder picker in tests."));
    else
        choosePortalFolder(start, title, done);
}

// org.freedesktop.portal.FileChooser, which Omarchy routes to its own picker.
// The answer comes later as a Response signal on a request object whose path
// follows from our bus name and a token, so we listen before asking.
void Backend::choosePortalFolder(const QString &start, const QString &title,
                                 std::function<void(const QString &, const QString &)> done) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        done({}, tr("no session bus."));
        return;
    }
    const QString token = "drover" + QUuid::createUuid().toString(QUuid::Id128);
    const QString sender = bus.baseService().mid(1).replace('.', '_');
    const QString requestPath = "/org/freedesktop/portal/desktop/request/" + sender + '/' + token;

    // One listener per request, gone once it answers.
    auto *listener = new PortalRequest(this);
    connect(listener, &PortalRequest::answered, this, [listener, done](uint response, const QVariantMap &results) {
        listener->deleteLater();
        QString folder;
        QStringList uris = results.value("uris").toStringList();
        if (uris.isEmpty() && results.value("uris").canConvert<QDBusArgument>())
            results.value("uris").value<QDBusArgument>() >> uris;
        if (response == 0 && !uris.isEmpty())
            folder = QUrl(uris.first()).toLocalFile();
        // 1 is a cancel, which needs no message.
        done(folder, response > 1 ? tr("the picker ended with an error.") : QString());
    });
    bus.connect("org.freedesktop.portal.Desktop", requestPath, "org.freedesktop.portal.Request", "Response",
                listener, SLOT(response(uint, QVariantMap)));

    auto message = QDBusMessage::createMethodCall("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                                  "org.freedesktop.portal.FileChooser", "OpenFile");
    QVariantMap options{{"handle_token", token}, {"directory", true}, {"modal", true},
                        {"current_folder", QByteArray(start.toUtf8() + '\0')}};
    message << QString() << title << options;
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(message), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [watcher, listener, done] {
        watcher->deleteLater();
        const QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        if (reply.isError()) {
            listener->deleteLater();
            done({}, reply.error().message());
        }
    });
}

void Backend::closeWorkspace(const QString &workspaceId) {
    if (!m_busy.isEmpty() || workspaceId.isEmpty())
        return;
    const QString program = herdr();
    if (program.isEmpty()) {
        setNotice(tr("herdr is not installed."), true);
        return;
    }
    const QString label = m_workspaces.value(workspaceId, workspaceId);
    setBusy("close");
    if (!m_closeAction.isEmpty()) {
        invokeCloseAction(workspaceId, label);
        return;
    }
    run(program, {"workspace", "close", workspaceId}, [this, label](int code, const QByteArray &out, const QByteArray &err) {
        setBusy({});
        const QString error = commandError(out, err, code);
        if (!error.isEmpty()) {
            setNotice(tr("Couldn't close %1: %2").arg(label, error), true);
            return;
        }
        setNotice(tr("Closed %1.").arg(label), false);
        refresh();
    });
}

// herdr's CLI invokes a plugin action only for whatever is focused; its
// socket API takes the workspace as the action's context.
void Backend::invokeCloseAction(const QString &workspaceId, const QString &label) {
    const int dot = m_closeAction.lastIndexOf('.');
    const QJsonObject request{
        {"id", "drover:close"},
        {"method", "plugin.action.invoke"},
        {"params", QJsonObject{{"plugin_id", m_closeAction.left(dot)},
                               {"action_id", m_closeAction.mid(dot + 1)},
                               {"context", QJsonObject{{"workspace_id", workspaceId}, {"workspace_label", label}}}}}};

    auto *socket = new QLocalSocket(this);
    auto *timer = new QTimer(socket);
    timer->setSingleShot(true);
    auto finish = [this, socket, label](const QString &error) {
        if (socket->property("done").toBool())
            return;
        socket->setProperty("done", true);
        socket->deleteLater();
        setBusy({});
        if (!error.isEmpty()) {
            setNotice(tr("Couldn't close %1: %2").arg(label, error), true);
            return;
        }
        setNotice(tr("Closed %1.").arg(label), false);
        refresh();
    };
    connect(timer, &QTimer::timeout, socket, [finish] { finish(tr("no answer within a few seconds.")); });
    connect(socket, &QLocalSocket::errorOccurred, socket, [socket, finish](QLocalSocket::LocalSocketError) {
        finish(tr("herdr's socket: %1").arg(socket->errorString()));
    });
    connect(socket, &QLocalSocket::connected, socket, [socket, request] {
        socket->write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    });
    connect(socket, &QLocalSocket::readyRead, socket, [socket, finish] {
        if (!socket->canReadLine())
            return;
        const QByteArray line = socket->readLine();
        const auto error = errorObject(line, {});
        finish(error.isEmpty() ? QString() : error.value("message").toString(error.value("code").toString()));
    });
    timer->start(m_timeout);
    socket->connectToServer(m_socketPath);
}

bool Backend::meaningfulTitle(const QString &title, const QString &kind) {
    const QString text = title.trimmed().toLower();
    if (text.isEmpty() || text.startsWith('~') || text.startsWith('/') || text.contains('@'))
        return false;
    // What agents call their terminal before they know the task.
    static const QStringList generic{"claude", "claude code", "codex", "opencode", "gemini", "gemini cli",
                                     "agy", "antigravity", "antigravity-cli", "amp", "cursor", "cursor agent",
                                     "pi", "droid", "aider", "copilot", "cline", "devin", "omp", "mastracode",
                                     "kimi", "kiro", "grok", "hermes", "kilo", "qodercli", "qwen", "letta",
                                     "maki", "muse"};
    return text != kind.toLower() && !generic.contains(text);
}

QString Backend::tabLabel(const QString &title) {
    const QString text = title.simplified();
    return text.size() <= 40 ? text : text.left(39).trimmed() + QChar(0x2026);
}

// Agents drover started carry a made-up name (work-81t). Once the agent
// titles its terminal after the first question, the tab takes that title
// and the name goes, so herdr and drover show the title, as for any agent.
void Backend::nameStartedAgents(const QList<Agent> &agents) {
    if (m_unnamed.isEmpty())
        return;
    QSet<QString> live;
    for (const auto &agent : agents) {
        live.insert(agent.paneId);
        if (m_unnamed.contains(agent.paneId))
            m_unnamedSeen.insert(agent.paneId);
        const auto given = m_unnamed.constFind(agent.paneId);
        if (given == m_unnamed.constEnd() || !meaningfulTitle(agent.terminalTitle, agent.kind))
            continue;
        const QString name = *given;
        m_unnamed.remove(agent.paneId);
        m_unnamedSeen.remove(agent.paneId);
        if (!agent.tabId.isEmpty())
            run(herdr(), {"tab", "rename", agent.tabId, tabLabel(agent.terminalTitle)}, [](int, auto, auto) {});
        // Only the name drover gave goes; one the user chose stays.
        if (agent.name == name)
            run(herdr(), {"agent", "rename", agent.paneId, "--clear"}, [this](int, auto, auto) { refresh(); });
    }
    // An agent just started may not be listed yet; one listed and then gone
    // is forgotten.
    for (auto it = m_unnamed.begin(); it != m_unnamed.end();) {
        if (!live.contains(it.key()) && m_unnamedSeen.remove(it.key()))
            it = m_unnamed.erase(it);
        else
            ++it;
    }
}

void Backend::launchAgent(const QString &pane, const QString &label, const QString &kind, int attempt) {
    const QString name = agentName(label, QString::number(QDateTime::currentMSecsSinceEpoch() % 46656, 36));
    // herdr waits until the agent is ready for input, up to 30 seconds.
    run(herdr(), {"agent", "start", name, "--kind", kind, "--pane", pane},
        [this, pane, label, kind, name, attempt](int code, const QByteArray &out, const QByteArray &err) {
            const QString error = commandError(out, err, code);
            // Blocked at startup (a trust prompt, say) still means started:
            // its question shows in the panel.
            if (error.isEmpty() || errorCode(out, err) == "agent_not_ready") {
                m_unnamed.insert(pane, name);
                setBusy({});
                setNotice(tr("Started %1 in %2.").arg(kind, label), false);
                m_pendingSelect = pane;
                refresh();
                return;
            }
            // A brand-new tab's shell may not be at its prompt yet.
            if (attempt < 3 && code != TimedOut) {
                QTimer::singleShot(1000, this, [this, pane, label, kind, attempt] { launchAgent(pane, label, kind, attempt + 1); });
                return;
            }
            setBusy({});
            setNotice(tr("Couldn't start %1 in %2: %3").arg(kind, label, error), true);
        },
        45000);
}

QHash<QString, QString> Backend::parseWorkspaces(const QByteArray &json) {
    QHash<QString, QString> labels;
    const auto list = QJsonDocument::fromJson(json).object().value("result").toObject().value("workspaces").toArray();
    for (const auto &value : list) {
        const auto workspace = value.toObject();
        labels.insert(workspace.value("workspace_id").toString(), workspace.value("label").toString());
    }
    return labels;
}

QList<Agent> Backend::parseAgents(const QByteArray &json, const QHash<QString, QString> &workspaces,
                                  const QString &home, QString *error) {
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(json, &parseError);
    const auto result = document.object().value("result").toObject();
    if (parseError.error != QJsonParseError::NoError || !result.value("agents").isArray()) {
        if (error)
            *error = tr("unexpected answer from herdr agent list.");
        return {};
    }

    QList<Agent> agents;
    for (const auto &value : result.value("agents").toArray()) {
        const auto object = value.toObject();
        Agent agent;
        agent.paneId = object.value("pane_id").toString();
        agent.pane = agent.paneId;
        agent.kind = object.value("agent").toString();
        agent.status = object.value("agent_status").toString("unknown");
        agent.terminalId = object.value("terminal_id").toString();
        agent.tabId = object.value("tab_id").toString();
        agent.name = object.value("name").toString();
        agent.terminalTitle = object.value("terminal_title_stripped").toString().trimmed();
        agent.sessionId = object.value("agent_session").toObject().value("value").toString();
        agent.focused = object.value("focused").toBool();
        agent.workspaceId = object.value("workspace_id").toString();
        agent.workspace = workspaces.value(agent.workspaceId, agent.workspaceId);
        QString cwd = object.value("foreground_cwd").toString(object.value("cwd").toString());
        if (!home.isEmpty() && (cwd == home || cwd.startsWith(home + '/')))
            cwd = '~' + cwd.mid(home.size());
        agent.cwd = cwd;
        // A name given with `herdr agent rename` wins, then the title the agent
        // sets for its terminal, then what it is and where.
        agent.title = object.value("name").toString();
        if (agent.title.isEmpty())
            agent.title = object.value("terminal_title_stripped").toString().trimmed();
        if (agent.title.isEmpty())
            agent.title = agent.kind + " · " + QFileInfo(cwd).fileName();
        if (!agent.paneId.isEmpty())
            agents.append(agent);
    }
    return agents;
}

void Backend::setError(const QString &error) {
    if (error == m_error)
        return;
    m_error = error;
    emit errorChanged();
}

void Backend::setNotice(const QString &notice, bool isError) {
    m_notice = notice;
    m_noticeIsError = isError;
    if (!notice.isEmpty())
        m_noticeTimer.start();
    emit noticeChanged();
}

void Backend::setBusy(const QString &busy) {
    if (busy == m_busy)
        return;
    m_busy = busy;
    emit busyChanged();
}
