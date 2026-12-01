#include "asker.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMetaMethod>
#include <QRegularExpression>
#include <QTimer>

#include "hook.h"

Asker::Asker(QObject *parent) : QObject(parent) {}

Asker::~Asker() {
    // Hooks still waiting get no answer: Claude asks in the terminal.
    for (const auto &request : std::as_const(m_requests))
        if (request.socket)
            request.socket->abort();
}

bool Asker::listen(const QString &name) {
    m_server = new QLocalServer(this);
    QLocalServer::removeServer(name);
    if (!m_server->listen(name))
        return false;
    connect(m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *socket = m_server->nextPendingConnection()) {
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
                if (socket->property("accepted").toBool())
                    return;
                QByteArray buffer = socket->property("buffer").toByteArray() + socket->readAll();
                if (!buffer.contains('\n')) {
                    socket->setProperty("buffer", buffer);
                    return;
                }
                socket->setProperty("accepted", true);
                const QJsonObject ask = QJsonDocument::fromJson(buffer.left(buffer.indexOf('\n'))).object();
                accept(socket, ask);
            });
        }
    });
    return true;
}

int Asker::readHold(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*ask_hold\s*=\s*"?(\d+)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1).toInt();
    }
    return 180;
}

QString Asker::readLook(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*stage\s*=\s*"?(fence|spotlight)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1);
    }
    return QStringLiteral("fence");
}

bool Asker::known(const QJsonObject &ask) const {
    // Only an agent drover knows, and its own session: an agent started
    // inside another agent's pane (a script, `claude -p`) inherits the pane.
    const auto agent = m_agents.constFind(ask.value("pane").toString());
    if (agent == m_agents.constEnd())
        return false;
    const QString session = ask.value("session").toString();
    // An answer typed into the pane later must reach this very agent.
    if (ask.value("kind").toString() == "reply") {
        if (!agent->sessionId.isEmpty())
            return agent->sessionId == session;
        // Claude always reports a session id in herdr when active; other
        // agents (e.g. agy without herdr integration) may not.
        return agent->kind != QLatin1String("claude");
    }
    return agent->sessionId.isEmpty() || session.isEmpty() || agent->sessionId == session;
}

void Asker::accept(QLocalSocket *socket, const QJsonObject &ask) {
    const QString kind = ask.value("kind").toString();
    const QString pane = ask.value("pane").toString();
    const bool reply = kind == "reply";
    if ((kind != "question" && kind != "permission" && !(reply && m_replies)) || pane.isEmpty()) {
        socket->write("{}\n");
        socket->flush();
        socket->disconnectFromServer();
        return;
    }
    if (known(ask)) {
        admit(socket, ask);
        return;
    }
    // A new agent, or a new session in its pane (/clear, a restart), isn't
    // in the last listing yet: ask for another and decide on that one.
    const int token = m_nextId++;
    m_unsure.append({token, socket, ask});
    emit listingWanted();
    QTimer::singleShot(1500, this, [this, token] {
        for (int i = 0; i < m_unsure.size(); ++i) {
            if (m_unsure.at(i).token != token)
                continue;
            const Unsure unsure = m_unsure.takeAt(i);
            if (unsure.socket && unsure.socket->state() == QLocalSocket::ConnectedState) {
                unsure.socket->write("{}\n");
                unsure.socket->flush();
                unsure.socket->disconnectFromServer();
            }
            return;
        }
    });
}

void Asker::admit(QLocalSocket *socket, const QJsonObject &ask) {
    const QString kind = ask.value("kind").toString();
    const QString pane = ask.value("pane").toString();
    const bool reply = kind == "reply";
    const auto passNow = [socket] {
        if (!socket || socket->state() != QLocalSocket::ConnectedState)
            return;
        socket->write("{}\n");
        socket->flush();
        socket->disconnectFromServer();
    };
    // A question for the agent the user is looking at goes to its terminal;
    // a permission prompt is there already.
    if (m_watching && m_watching(pane)) {
        passNow();
        return;
    }

    const QVariantMap first = current();
    const int count = m_requests.size();
    const QSet<QString> asking = askingPanes();

    // A structured hook takes precedence over any pending terminal fallback.
    cancelBlockedFallback(pane);

    // A new request from the same agent means it no longer waits for the
    // older one (it was answered in the terminal).
    for (int i = m_requests.size() - 1; i >= 0; --i)
        if (m_requests.at(i).ask.value("pane").toString() == pane)
            remove(m_requests.at(i).id);

    Request request;
    request.id = m_nextId++;
    request.ask = ask;
    const int id = request.id;
    if (reply) {
        // Nothing waits for it: the hook has already gone. It stands behind
        // the dialogs and prompts, which hold an agent up.
        if (socket)
            socket->disconnectFromServer();
        m_requests.append(request);
        changed(first, count, asking);
        emit arrived();
        return;
    }
    request.socket = socket;
    if (kind == "question" && m_hold > 0) {
        request.hold = new QTimer(this);
        request.hold->setSingleShot(true);
        request.hold->setInterval(m_hold * 1000);
        connect(request.hold, &QTimer::timeout, this, [this, id] { pass(id); });
        request.hold->start();
    }
    connect(socket, &QLocalSocket::disconnected, this, [this, id] {
        // The agent stopped waiting (Esc in the terminal, Claude's timeout).
        if (indexOf(id) < 0)
            return;
        const QVariantMap first = current();
        const int count = m_requests.size();
        const QSet<QString> asking = askingPanes();
        remove(id);
        changed(first, count, asking);
    });
    int at = m_requests.size();
    for (int i = 0; i < m_requests.size(); ++i) {
        const QString existingKind = m_requests.at(i).ask.value("kind").toString();
        if (existingKind == "terminal" || existingKind == "reply") {
            at = i;
            break;
        }
    }
    m_requests.insert(at, request);
    changed(first, count, asking);
    emit arrived();
}

void Asker::recheck() {
    if (!m_watching || m_requests.isEmpty())
        return;
    // The user now looks at an agent that asks here: the terminal has it.
    QList<int> watched;
    QHash<QString, bool> looked;
    for (const auto &request : std::as_const(m_requests)) {
        const QString pane = request.ask.value("pane").toString();
        if (!looked.contains(pane))
            looked.insert(pane, m_watching(pane));
        if (looked.value(pane))
            watched << request.id;
    }
    for (int id : watched)
        pass(id);
}

void Asker::replyWith(int id, const QString &text) {
    const int i = indexOf(id);
    if (i < 0 || m_requests.at(i).ask.value("kind").toString() != "reply")
        return;
    // One line: a newline would send what comes before it on its own.
    const QString line = QString(text).replace(QRegularExpression("[\\r\\n]+"), " ").trimmed();
    if (line.isEmpty())
        return;
    const QJsonObject ask = m_requests.at(i).ask;
    const QString pane = ask.value("pane").toString();
    const auto agent = m_agents.constFind(pane);
    const QString session = (agent != m_agents.constEnd() && agent->sessionId.isEmpty())
                                ? QString()
                                : ask.value("session").toString();
    pass(id);
    emit typeRequested(pane, session, line);
}

void Asker::answerTerminal(int id, const QString &text) {
    const int i = indexOf(id);
    if (i < 0 || m_requests.at(i).ask.value("kind").toString() != "terminal")
        return;
    const QString pane = m_requests.at(i).ask.value("pane").toString();
    const QString line = QString(text).replace(QRegularExpression("[\\r\\n]+"), " ").trimmed();
    m_dismissedBlocked.insert(pane);
    pass(id);
    emit terminalAnswerRequested(pane, line);
}

QString Asker::terminalExcerpt(const QString &screen, int maxLines) {
    static const QRegularExpression ansi(R"(\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\a]*\a)");
    static const QRegularExpression separator(R"(^[\s─━═\-_=~•·│┃┌┐└┘├┤┬┴┼╭╮╰╯]+$)");
    QString clean = screen;
    clean.remove(ansi);
    clean.remove('\r');
    const QStringList raw = clean.split('\n');
    QStringList lines;
    for (auto it = raw.crbegin(); it != raw.crend() && lines.size() < maxLines; ++it) {
        const QString trimmed = it->trimmed();
        if (trimmed.isEmpty() || separator.match(trimmed).hasMatch())
            continue;
        lines.prepend(trimmed);
    }
    return lines.join('\n');
}

bool Asker::readReplies(const QString &configFile) {
    QFile file(configFile);
    if (file.open(QIODevice::ReadOnly)) {
        static const QRegularExpression line(R"re(^\s*ask_replies\s*=\s*"?(\w+)"?\s*$)re",
                                             QRegularExpression::MultilineOption);
        const auto match = line.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return !QStringList{"no", "off", "false", "0"}.contains(match.captured(1).toLower());
    }
    return true;
}

int Asker::indexOf(int id) const {
    for (int i = 0; i < m_requests.size(); ++i)
        if (m_requests.at(i).id == id)
            return i;
    return -1;
}

void Asker::remove(int id) {
    const int i = indexOf(id);
    if (i < 0)
        return;
    Request request = m_requests.takeAt(i);
    if (request.hold)
        request.hold->deleteLater();
    if (request.socket) {
        request.socket->disconnect(this);
        if (request.socket->state() == QLocalSocket::ConnectedState) {
            // An unanswered hook prints nothing: Claude asks itself.
            request.socket->write("{}\n");
            request.socket->flush();
            request.socket->disconnectFromServer();
        }
    }
}

void Asker::reply(int id, const QJsonObject &output) {
    const int i = indexOf(id);
    if (i < 0)
        return;
    const QVariantMap first = current();
    const int count = m_requests.size();
    const QSet<QString> asking = askingPanes();
    Request request = m_requests.takeAt(i);
    if (request.hold)
        request.hold->deleteLater();
    // Avoid immediately popping up a terminal fallback while the agent is still
    // transitioning out of `blocked` after a hook answer.
    const QString pane = request.ask.value("pane").toString();
    if (m_agents.value(pane).status == QLatin1String("blocked"))
        m_dismissedBlocked.insert(pane);
    if (request.socket && request.socket->state() == QLocalSocket::ConnectedState) {
        request.socket->disconnect(this);
        request.socket->write(QJsonDocument(QJsonObject{{"output", output}}).toJson(QJsonDocument::Compact) + '\n');
        request.socket->flush();
        request.socket->disconnectFromServer();
    }
    changed(first, count, asking);
}

void Asker::changed(const QVariantMap &firstBefore, int countBefore, const QSet<QString> &askingBefore) {
    if (current() != firstBefore)
        emit currentChanged();
    if (qMax(0, countBefore - 1) != waiting())
        emit waitingChanged();
    if (askingPanes() != askingBefore)
        emit askingChanged();
}

void Asker::answer(int id, const QStringList &answers) {
    const int i = indexOf(id);
    if (i < 0 || m_requests.at(i).ask.value("kind").toString() != "question")
        return;
    reply(id, Hook::questionOutput(m_requests.at(i).ask.value("input").toObject(), answers));
}

void Asker::allow(int id, bool always) {
    const int i = indexOf(id);
    if (i < 0 || m_requests.at(i).ask.value("kind").toString() != "permission")
        return;
    reply(id, Hook::allowOutput(always ? m_requests.at(i).ask.value("suggestions").toArray() : QJsonArray()));
}

void Asker::deny(int id, const QString &message) {
    const int i = indexOf(id);
    if (i < 0 || m_requests.at(i).ask.value("kind").toString() != "permission")
        return;
    const QString text = message.trimmed();
    reply(id, Hook::denyOutput(text.isEmpty() ? QStringLiteral("The user doesn't want to proceed with this tool use.")
                                              : text,
                               text.isEmpty()));
}

void Asker::pass(int id) {
    const int i = indexOf(id);
    if (i < 0)
        return;
    const QString kind = m_requests.at(i).ask.value("kind").toString();
    const QString pane = m_requests.at(i).ask.value("pane").toString();
    if (kind == "terminal" || (kind == "permission" && m_agents.value(pane).status == QLatin1String("blocked")))
        m_dismissedBlocked.insert(pane);
    const QVariantMap first = current();
    const int count = m_requests.size();
    const QSet<QString> asking = askingPanes();
    remove(id);
    changed(first, count, asking);
}

QSet<QString> Asker::askingPanes() const {
    QSet<QString> panes;
    for (const auto &request : m_requests) {
        const QString kind = request.ask.value("kind").toString();
        if (kind != "permission" && kind != "terminal")
            panes.insert(request.ask.value("pane").toString());
    }
    return panes;
}

QVariantMap Asker::current() const {
    if (m_requests.isEmpty())
        return {};
    const Request &request = m_requests.first();
    const QJsonObject &ask = request.ask;
    const QString pane = ask.value("pane").toString();
    const Agent agent = m_agents.value(pane);
    const QString tool = ask.value("tool").toString();
    const QJsonObject input = ask.value("input").toObject();
    const QString kind = ask.value("kind").toString();
    QVariantMap map{
        {"id", request.id},
        {"kind", kind},
        {"pane", pane},
        {"title", agent.title},
        {"workspace", agent.workspace},
        {"cwd", agent.cwd},
        {"agentKind", agent.kind},
        {"tool", toolLabel(tool)},
    };
    if (kind == "question") {
        map.insert("questions", input.value("questions").toArray().toVariantList());
    } else if (kind == "reply") {
        map.insert("text", input.value("text").toString());
        map.insert("yesNo", input.value("yesNo").toBool());
    } else if (kind == "terminal") {
        map.insert("text", input.value("text").toString());
    } else {
        map.insert("detail", detail(tool, input));
        map.insert("always", alwaysWhat(ask.value("suggestions").toArray()));
    }
    return map;
}

QString Asker::detail(const QString &tool, const QJsonObject &input) {
    const auto text = [&](const char *key) { return input.value(key).toString(); };
    QString home = QDir::homePath();
    const auto shortPath = [&](QString path) {
        if (path == home || path.startsWith(home + '/'))
            path = '~' + path.mid(home.size());
        return path;
    };
    if (tool == "Bash")
        return text("command");
    if (!text("file_path").isEmpty())
        return shortPath(text("file_path"));
    if (!text("notebook_path").isEmpty())
        return shortPath(text("notebook_path"));
    if (!text("url").isEmpty())
        return text("url");
    if (!text("path").isEmpty())
        return shortPath(text("path"));
    if (!text("pattern").isEmpty())
        return text("pattern");
    if (!text("command").isEmpty())
        return text("command");
    if (!text("description").isEmpty())
        return text("description");
    // Anything else (an MCP tool's arguments): its values as lines, not JSON.
    QStringList lines;
    for (auto it = input.constBegin(); it != input.constEnd(); ++it) {
        QString value;
        if (it->isString())
            value = it->toString();
        else if (it->isDouble() || it->isBool())
            value = it->toVariant().toString();
        else if (it->isArray()) {
            QStringList items;
            for (const auto &item : it->toArray())
                if (item.isString() || item.isDouble())
                    items << item.toVariant().toString();
            value = items.join(", ");
        }
        value = value.simplified();
        if (value.isEmpty())
            continue;
        if (value.size() > 160)
            value = value.left(160) + QString::fromUtf8("…");
        lines << it.key() + ": " + value;
    }
    return lines.join('\n');
}

QString Asker::toolLabel(const QString &tool) {
    // mcp__claude_ai_Linear__save_issue: Linear save_issue.
    if (!tool.startsWith("mcp__"))
        return tool;
    const QStringList parts = tool.mid(5).split("__");
    if (parts.size() < 2)
        return tool;
    QString server = parts.first();
    if (server.startsWith("claude_ai_"))
        server = server.mid(10);
    server.replace('_', ' ');
    return server + ' ' + parts.mid(1).join("__");
}

QString Asker::alwaysWhat(const QJsonArray &suggestions) {
    QStringList parts;
    const QString home = QDir::homePath();
    for (const auto &value : suggestions) {
        const QJsonObject suggestion = value.toObject();
        const QString type = suggestion.value("type").toString();
        if (type == "addRules" || type == "replaceRules") {
            if (suggestion.value("behavior").toString("allow") != "allow")
                continue;
            for (const auto &rule : suggestion.value("rules").toArray()) {
                const QJsonObject r = rule.toObject();
                const QString content = r.value("ruleContent").toString();
                parts << (content.isEmpty() ? r.value("toolName").toString()
                                            : r.value("toolName").toString() + '(' + content + ')');
            }
        } else if (type == "setMode") {
            const QString mode = suggestion.value("mode").toString();
            parts << (mode == "acceptEdits" ? tr("file edits") : mode);
        } else if (type == "addDirectories") {
            for (const auto &dir : suggestion.value("directories").toArray()) {
                QString path = dir.toString();
                if (path == home || path.startsWith(home + '/'))
                    path = '~' + path.mid(home.size());
                parts << path;
            }
        }
    }
    return parts.join(", ");
}

bool Asker::hasRequestFor(const QString &pane) const {
    for (const auto &request : m_requests)
        if (request.ask.value("pane").toString() == pane)
            return true;
    return false;
}

void Asker::cancelBlockedFallback(const QString &pane) {
    if (QTimer *timer = m_pendingBlocked.take(pane))
        timer->deleteLater();
}

void Asker::scheduleBlockedFallback(const QString &pane) {
    if (m_pendingBlocked.contains(pane) || m_dismissedBlocked.contains(pane) || hasRequestFor(pane))
        return;
    if (!isSignalConnected(QMetaMethod::fromSignal(&Asker::paneReadRequested)))
        return;
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(m_blockedDelay);
    m_pendingBlocked.insert(pane, timer);
    connect(timer, &QTimer::timeout, this, [this, pane, timer] {
        if (m_pendingBlocked.value(pane) == timer)
            m_pendingBlocked.remove(pane);
        timer->deleteLater();
        const auto agent = m_agents.constFind(pane);
        if (agent == m_agents.constEnd() || agent->status != QLatin1String("blocked"))
            return;
        if (m_dismissedBlocked.contains(pane) || hasRequestFor(pane))
            return;
        if (m_watching && m_watching(pane))
            return;
        emit paneReadRequested(pane);
    });
    timer->start();
}

void Asker::setPaneText(const QString &pane, const QString &text) {
    const auto agent = m_agents.constFind(pane);
    if (agent == m_agents.constEnd() || agent->status != QLatin1String("blocked"))
        return;
    if (m_dismissedBlocked.contains(pane) || (m_watching && m_watching(pane)))
        return;
    const QString excerpt = terminalExcerpt(text);
    const QVariantMap first = current();
    const int count = m_requests.size();
    const QSet<QString> asking = askingPanes();
    for (auto &req : m_requests) {
        if (req.ask.value("pane").toString() != pane)
            continue;
        // Never replace a richer structured hook request.
        if (req.ask.value("kind").toString() != "terminal")
            return;
        QJsonObject input = req.ask.value("input").toObject();
        input.insert("text", excerpt);
        req.ask.insert("input", input);
        changed(first, count, asking);
        return;
    }
    Request request;
    request.id = m_nextId++;
    request.ask = QJsonObject{
        {"kind", "terminal"},
        {"pane", pane},
        {"session", agent->sessionId},
        {"input", QJsonObject{{"text", excerpt}}},
    };
    request.seenBlocked = true;
    // Behind structured dialogs/permissions, ahead of end-of-turn replies.
    int at = m_requests.size();
    for (int i = 0; i < m_requests.size(); ++i) {
        if (m_requests.at(i).ask.value("kind").toString() == "reply") {
            at = i;
            break;
        }
    }
    m_requests.insert(at, request);
    changed(first, count, asking);
    emit arrived();
}

void Asker::agentsListed(const QList<Agent> &agents) {
    m_agents.clear();
    for (const auto &agent : agents)
        m_agents.insert(agent.paneId, agent);
    // Clear dismissed markers once an agent leaves the blocked state.
    for (auto it = m_dismissedBlocked.begin(); it != m_dismissedBlocked.end();) {
        const auto agent = m_agents.constFind(*it);
        if (agent == m_agents.constEnd() || agent->status != QLatin1String("blocked"))
            it = m_dismissedBlocked.erase(it);
        else
            ++it;
    }
    // Cancel pending fallback timers for agents no longer blocked.
    for (auto it = m_pendingBlocked.begin(); it != m_pendingBlocked.end();) {
        const auto agent = m_agents.constFind(it.key());
        if (agent == m_agents.constEnd() || agent->status != QLatin1String("blocked")
            || m_dismissedBlocked.contains(it.key())) {
            it.value()->deleteLater();
            it = m_pendingBlocked.erase(it);
        } else {
            ++it;
        }
    }
    // Requests waiting for a listing that knows their agent.
    for (int i = 0; i < m_unsure.size();) {
        if (known(m_unsure.at(i).ask)) {
            const Unsure unsure = m_unsure.takeAt(i);
            const bool gone = !unsure.socket || unsure.socket->state() != QLocalSocket::ConnectedState;
            // A hook that stopped waiting meanwhile is over, unless it never
            // waits (a turn's last question).
            if (!gone || unsure.ask.value("kind").toString() == "reply")
                admit(unsure.socket, unsure.ask);
        } else {
            ++i;
        }
    }

    const QVariantMap first = current();
    const int count = m_requests.size();
    const QSet<QString> asking = askingPanes();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QList<int> gone;
    for (auto &request : m_requests) {
        const QString pane = request.ask.value("pane").toString();
        const auto agent = m_agents.constFind(pane);
        if (agent == m_agents.constEnd()) {
            // A pane missing for a few seconds has closed.
            if (!request.missingSince)
                request.missingSince = now;
            else if (now - request.missingSince >= 2900)
                gone << request.id;
            continue;
        }
        request.missingSince = 0;
        const QString kind = request.ask.value("kind").toString();
        // A turn's last question: once the agent has stopped and then works
        // again, someone answered it in the terminal.
        if (kind == "reply") {
            if (agent->status == "idle" || agent->status == "done")
                request.seenBlocked = true;
            else if (request.seenBlocked)
                gone << request.id;
            continue;
        }
        if (kind == "terminal") {
            if (agent->status != "blocked")
                gone << request.id;
            continue;
        }
        if (kind != "permission")
            continue;
        // herdr sees the prompt in the terminal; once it doesn't any more,
        // someone answered it there.
        if (agent->status == "blocked")
            request.seenBlocked = true;
        else if (request.seenBlocked)
            gone << request.id;
    }
    for (int id : gone)
        remove(id);

    // Universal fallback: any blocked agent without an active hook request
    // gets a stage card with its visible terminal prompt.
    for (const auto &agent : agents) {
        if (agent.status == QLatin1String("blocked") && !(m_watching && m_watching(agent.paneId)))
            scheduleBlockedFallback(agent.paneId);
    }

    // Also when only the title or workspace on stage changed.
    changed(first, count, asking);
}
