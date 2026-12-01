#include "hook.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <unistd.h>

namespace Hook {

QString serverName() {
    // A full path in the user's runtime folder: a bare name would land in
    // the temporary folder, which an agent's environment may move elsewhere.
    QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtime.isEmpty())
        runtime = QStringLiteral("/run/user/%1").arg(getuid());
    return runtime + QStringLiteral("/drover-ask");
}

bool endsWithQuestion(const QString &message) {
    const QStringList lines = message.split('\n', Qt::SkipEmptyParts);
    for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
        QString line = *it;
        // Markdown around the end of the sentence: **bold?**, `code?`, _x?_
        static const QRegularExpression trailing(R"([\s*_`)\]"'»“”]+$)");
        line.remove(trailing);
        if (line.isEmpty())
            continue;
        return line.endsWith('?');
    }
    return false;
}

QString plainText(const QString &markdown) {
    QString text = markdown;
    // Code blocks: their content, without the fences.
    static const QRegularExpression fence(R"(^\s*```[^\n]*$\n?)", QRegularExpression::MultilineOption);
    text.remove(fence);
    // [text](url) and ![alt](url): the text.
    static const QRegularExpression link(R"(!?\[([^\]\n]*)\]\([^)\s]*\))");
    text.replace(link, "\\1");
    // <https://...>: the address.
    static const QRegularExpression angled(R"(<(https?://[^>\s]+)>)");
    text.replace(angled, "\\1");
    // Headings, emphasis and code marks.
    static const QRegularExpression heading(R"(^\s{0,3}#{1,6}\s+)", QRegularExpression::MultilineOption);
    text.remove(heading);
    // Only **: __ is in names (__init__.py, mcp__server__tool).
    static const QRegularExpression strong(R"(\*\*(?=\S)(.+?)(?<=\S)\*\*)");
    text.replace(strong, "\\1");
    static const QRegularExpression code(R"(`([^`\n]+)`)");
    text.replace(code, "\\1");
    return text;
}

namespace {

// The sentences of a paragraph, each with its end mark. A period after a
// digit ends no sentence: Czech dates ("do 27. 11.") and ordinals.
QStringList sentences(const QString &paragraph) {
    QStringList list;
    static const QRegularExpression end(R"((?:(?<!\d)\.|[!?…])[.!?…]*(?=\s|$))");
    int from = 0;
    auto it = end.globalMatch(paragraph);
    while (it.hasNext()) {
        const auto match = it.next();
        const QString sentence = paragraph.mid(from, match.capturedEnd() - from).trimmed();
        if (!sentence.isEmpty())
            list << sentence;
        from = match.capturedEnd();
    }
    const QString rest = paragraph.mid(from).trimmed();
    if (!rest.isEmpty())
        list << rest;
    return list;
}

} // namespace

bool yesNoQuestion(const QString &message) {
    const QStringList paragraphs = plainText(message).trimmed().split(QRegularExpression(R"(\n\s*\n)"), Qt::SkipEmptyParts);
    if (paragraphs.isEmpty())
        return false;
    // The last paragraph asks; more than one question in it wants more than
    // a yes ("Shall I add it? And the date, delete or move it?").
    const QStringList list = sentences(paragraphs.last().simplified());
    QStringList questions;
    for (const QString &sentence : list) {
        QString bare = sentence;
        static const QRegularExpression trailing(R"([\s*_`)\]"'»“”]+$)");
        bare.remove(trailing);
        if (bare.endsWith('?'))
            questions << bare;
    }
    if (questions.size() != 1 || !list.last().contains('?'))
        return false;
    const QString question = questions.first().toLower();
    // Either this or that.
    static const QRegularExpression either(R"(\b(nebo|or|anebo|či)\b)",
                                           QRegularExpression::UseUnicodePropertiesOption);
    if (either.match(question).hasMatch())
        return false;
    // Which, what, how...: no yes answers it. Also after a word
    // ("A který dál?", "So which one?", "Na kdy to dát?").
    static const QSet<QString> asking{
        "what", "which", "who", "whom", "whose", "where", "when", "why", "how",
        "co", "čeho", "čemu", "čím", "kdo", "koho", "komu", "kým", "kde", "kam", "kdy", "kudy", "odkud",
        "dokdy", "proč", "kolik", "kolikrát", "nakolik", "čí", "čího", "jak", "jaký", "jaká", "jaké",
        "jakou", "jakého", "jakém", "jakým", "jací", "který", "která", "které", "kterou", "kterého",
        "kterém", "kterým", "kteří", "kterými", "kterých",
    };
    static const QRegularExpression word(R"(\w+)", QRegularExpression::UseUnicodePropertiesOption);
    auto words = word.globalMatch(question);
    for (int i = 0; i < 2 && words.hasNext(); ++i)
        if (asking.contains(words.next().captured()))
            return false;
    return true;
}

QString lastLines(const QString &message, int limit) {
    // The paragraph with the question, and what leads up to it, as far as
    // it fits.
    const QStringList paragraphs = message.trimmed().split(QRegularExpression(R"(\n\s*\n)"), Qt::SkipEmptyParts);
    QString text;
    for (auto it = paragraphs.crbegin(); it != paragraphs.crend(); ++it) {
        const QString next = text.isEmpty() ? it->trimmed() : it->trimmed() + "\n\n" + text;
        if (!text.isEmpty() && next.size() > limit)
            break;
        text = next;
    }
    if (text.size() > limit)
        text = QString::fromUtf8("…") + text.right(limit);
    return text;
}

QString lastAgyMessage(const QString &transcriptPath) {
    if (transcriptPath.isEmpty())
        return {};
    QFile file(transcriptPath);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    // Read the tail of the transcript so large sessions stay fast.
    constexpr qint64 tailBytes = 256 * 1024;
    if (file.size() > tailBytes) {
        file.seek(file.size() - tailBytes);
        file.readLine();
    }
    const QList<QByteArray> lines = file.readAll().split('\n');
    for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
        const QByteArray raw = it->trimmed();
        if (raw.isEmpty())
            continue;
        const QJsonObject obj = QJsonDocument::fromJson(raw).object();
        const QString type = obj.value("type").toString();
        const QString source = obj.value("source").toString();
        if (type == "PLANNER_RESPONSE" || source == "MODEL") {
            for (const char *field : {"response", "text", "content"}) {
                const QString text = obj.value(field).toString().trimmed();
                if (!text.isEmpty())
                    return text;
            }
        }
    }
    return {};
}

QJsonObject request(const QJsonObject &input, const QHash<QString, QString> &env) {
    const QString pane = env.value("HERDR_PANE_ID");
    if (pane.isEmpty())
        return {};
    // A subagent's tool call: its parent agent is the one in the pane.
    if (!input.value("agent_id").toString().isEmpty())
        return {};

    // Antigravity CLI (agy) uses camelCase hook payloads (hookEventName).
    if (input.contains("hookEventName") && !input.contains("hook_event_name")) {
        const QString agyEvent = input.value("hookEventName").toString();
        if (agyEvent != "Stop")
            return {};
        if (input.value("continuationActive").toBool())
            return {};
        const QString reason = input.value("terminationReason").toString();
        if (!reason.isEmpty() && reason != "NO_TOOL_CALL")
            return {};
        QString text = input.value("lastAssistantMessage").toString();
        if (text.isEmpty())
            text = lastAgyMessage(input.value("transcriptPath").toString());
        if (!endsWithQuestion(text))
            return {};
        return QJsonObject{
            {"kind", "reply"},
            {"pane", pane},
            {"session", input.value("conversationId").toString()},
            {"cwd", input.value("cwd").toString()},
            {"input", QJsonObject{{"text", lastLines(plainText(text))}, {"yesNo", yesNoQuestion(text)}}},
        };
    }

    const QString event = input.value("hook_event_name").toString();
    const QString tool = input.value("tool_name").toString();
    const QJsonObject toolInput = input.value("tool_input").toObject();
    QString kind;
    if (event == "Stop") {
        // A turn that ends with a question: the agent waits for an answer
        // with no dialog. Never while a Stop hook already made it go on.
        if (input.value("stop_hook_active").toBool())
            return {};
        const QString text = input.value("last_assistant_message").toString();
        if (!endsWithQuestion(text))
            return {};
        return QJsonObject{
            {"kind", "reply"},
            {"pane", pane},
            {"session", input.value("session_id").toString()},
            {"cwd", input.value("cwd").toString()},
            {"input", QJsonObject{{"text", lastLines(plainText(text))}, {"yesNo", yesNoQuestion(text)}}},
        };
    }
    if (event == "PreToolUse" && tool == "AskUserQuestion") {
        const QJsonArray questions = toolInput.value("questions").toArray();
        if (questions.isEmpty())
            return {};
        for (const auto &question : questions) {
            const QJsonObject q = question.toObject();
            const QJsonArray options = q.value("options").toArray();
            if (q.value("question").toString().isEmpty() || options.isEmpty())
                return {};
            // Previews (mockups, code to compare) need Claude's own dialog.
            for (const auto &option : options)
                if (option.toObject().contains("preview"))
                    return {};
        }
        kind = "question";
    } else if (event == "PermissionRequest" && !tool.isEmpty()) {
        // Claude's own dialogs (a question with previews, a plan to approve)
        // are no permission to say yes to: they stay in the terminal.
        if (tool == "AskUserQuestion" || tool == "ExitPlanMode")
            return {};
        kind = "permission";
    } else {
        return {};
    }
    return QJsonObject{
        {"kind", kind},
        {"pane", pane},
        {"session", input.value("session_id").toString()},
        {"cwd", input.value("cwd").toString()},
        {"tool", tool},
        {"input", toolInput},
        {"suggestions", input.value("permission_suggestions").toArray()},
    };
}

QByteArray run(const QByteArray &input, const QHash<QString, QString> &env, const QString &server,
               int connectTimeout) {
    const QJsonObject hookInput = QJsonDocument::fromJson(input).object();
    const QJsonObject ask = request(hookInput, env);
    if (ask.isEmpty())
        return {};
    QLocalSocket socket;
    socket.connectToServer(server);
    if (!socket.waitForConnected(connectTimeout))
        return {};
    socket.write(QJsonDocument(ask).toJson(QJsonDocument::Compact) + '\n');
    if (!socket.waitForBytesWritten(1000))
        return {};
    // An answer to a turn's last question is typed into the agent's pane
    // later; the agent doesn't wait, and a Stop hook that printed something
    // could make it go on.
    if (ask.value("kind").toString() == "reply")
        return {};
    // Drover answers whenever the user does; Claude's own timeout or the user
    // pressing Esc in the terminal ends the wait from the other side.
    QByteArray reply;
    while (!reply.contains('\n')) {
        if (!socket.waitForReadyRead(-1))
            return {};
        reply += socket.readAll();
    }
    const QJsonObject answer = QJsonDocument::fromJson(reply.left(reply.indexOf('\n'))).object();
    const QJsonObject output = answer.value("output").toObject();
    if (output.isEmpty())
        return {};
    return QJsonDocument(output).toJson(QJsonDocument::Compact) + '\n';
}

QJsonObject questionOutput(const QJsonObject &toolInput, const QStringList &answers) {
    QJsonObject updated = toolInput;
    QJsonObject byQuestion;
    const QJsonArray questions = toolInput.value("questions").toArray();
    for (int i = 0; i < questions.size() && i < answers.size(); ++i)
        byQuestion.insert(questions.at(i).toObject().value("question").toString(), answers.at(i));
    updated.insert("answers", byQuestion);
    return QJsonObject{{"hookSpecificOutput", QJsonObject{
        {"hookEventName", "PreToolUse"},
        {"permissionDecision", "allow"},
        {"updatedInput", updated},
    }}};
}

QJsonObject allowOutput(const QJsonArray &permissions) {
    QJsonObject decision{{"behavior", "allow"}};
    if (!permissions.isEmpty())
        decision.insert("updatedPermissions", permissions);
    return QJsonObject{{"hookSpecificOutput", QJsonObject{
        {"hookEventName", "PermissionRequest"},
        {"decision", decision},
    }}};
}

QJsonObject denyOutput(const QString &message, bool interrupt) {
    return QJsonObject{{"hookSpecificOutput", QJsonObject{
        {"hookEventName", "PermissionRequest"},
        {"decision", QJsonObject{{"behavior", "deny"}, {"message", message}, {"interrupt", interrupt}}},
    }}};
}

namespace {

// How long Claude lets the hook wait, in seconds. Drover decides when to give
// a question back to the terminal; this only ends a hook nobody answers.
constexpr int waitLimit = 86400;

const char *const events[] = {"PreToolUse", "PermissionRequest", "Stop"};

bool isOurs(const QJsonValue &group) {
    for (const auto &hook : group.toObject().value("hooks").toArray())
        if (hook.toObject().value("command").toString().contains("drover hook"))
            return true;
    return false;
}

QString load(const QString &path, QJsonObject *settings) {
    QFile file(path);
    if (!file.exists())
        return {};
    if (!file.open(QIODevice::ReadOnly))
        return QObject::tr("Can't read %1.").arg(path);
    const QByteArray data = file.readAll();
    if (data.trimmed().isEmpty())
        return {};
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(data, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return QObject::tr("%1 isn't valid JSON, so drover leaves it alone.").arg(path);
    *settings = document.object();
    return {};
}

// Claude writes its settings with two spaces; Qt indents with four.
QByteArray twoSpaces(const QByteArray &json) {
    QByteArray out;
    for (const QByteArray &line : json.split('\n')) {
        int spaces = 0;
        while (spaces < line.size() && line.at(spaces) == ' ')
            ++spaces;
        out += QByteArray(spaces / 2, ' ') + line.mid(spaces) + '\n';
    }
    out.chop(1);
    return out;
}

QString save(const QString &path, const QJsonObject &settings) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    if (QFile::exists(path)) {
        QFile::remove(path + ".drover-backup");
        QFile::copy(path, path + ".drover-backup");
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return QObject::tr("Can't write %1.").arg(path);
    file.write(twoSpaces(QJsonDocument(settings).toJson(QJsonDocument::Indented)));
    return file.commit() ? QString() : QObject::tr("Can't write %1.").arg(path);
}

QJsonObject withoutOurs(QJsonObject settings) {
    QJsonObject hooks = settings.value("hooks").toObject();
    for (const char *event : events) {
        QJsonArray kept;
        for (const auto &group : hooks.value(event).toArray())
            if (!isOurs(group))
                kept.append(group);
        if (kept.isEmpty())
            hooks.remove(event);
        else
            hooks.insert(event, kept);
    }
    if (hooks.isEmpty())
        settings.remove("hooks");
    else
        settings.insert("hooks", hooks);
    return settings;
}

} // namespace

QString install(const QString &settingsFile) {
    QJsonObject settings;
    if (const QString error = load(settingsFile, &settings); !error.isEmpty())
        return error;
    settings = withoutOurs(settings);
    QJsonObject hooks = settings.value("hooks").toObject();
    const QJsonObject hook{{"type", "command"}, {"command", command}, {"timeout", waitLimit}};
    const QJsonObject matchers{{"PreToolUse", "AskUserQuestion"}, {"PermissionRequest", "*"}};
    for (const char *event : events) {
        QJsonArray groups = hooks.value(event).toArray();
        // Stop has no matcher, and its hook only hands the question over.
        if (QLatin1String(event) == QLatin1String("Stop"))
            groups.append(QJsonObject{{"hooks", QJsonArray{QJsonObject{{"type", "command"}, {"command", command}, {"timeout", 10}}}}});
        else
            groups.append(QJsonObject{{"matcher", matchers.value(event)}, {"hooks", QJsonArray{hook}}});
        hooks.insert(event, groups);
    }
    settings.insert("hooks", hooks);
    return save(settingsFile, settings);
}

QString uninstall(const QString &settingsFile) {
    QJsonObject settings;
    if (const QString error = load(settingsFile, &settings); !error.isEmpty())
        return error;
    if (!installed(settingsFile))
        return {};
    return save(settingsFile, withoutOurs(settings));
}

bool installed(const QString &settingsFile) {
    QJsonObject settings;
    if (!load(settingsFile, &settings).isEmpty())
        return false;
    const QJsonObject hooks = settings.value("hooks").toObject();
    for (const char *event : events) {
        bool found = false;
        for (const auto &group : hooks.value(event).toArray())
            found = found || isOurs(group);
        if (!found)
            return false;
    }
    return true;
}

QString installAgy(const QString &hooksFile) {
    QJsonObject root;
    if (const QString error = load(hooksFile, &root); !error.isEmpty())
        return error;
    const QJsonObject handler{{"type", "command"}, {"command", command}, {"timeout", 10}};
    root.insert("drover", QJsonObject{{"Stop", QJsonArray{handler}}});
    return save(hooksFile, root);
}

QString uninstallAgy(const QString &hooksFile) {
    QJsonObject root;
    if (const QString error = load(hooksFile, &root); !error.isEmpty())
        return error;
    if (!root.contains("drover"))
        return {};
    root.remove("drover");
    return save(hooksFile, root);
}

bool installedAgy(const QString &hooksFile) {
    QJsonObject root;
    if (!load(hooksFile, &root).isEmpty())
        return false;
    const QJsonObject drover = root.value("drover").toObject();
    if (drover.isEmpty() || !drover.value("enabled").toBool(true))
        return false;
    for (const auto &handler : drover.value("Stop").toArray())
        if (handler.toObject().value("command").toString().contains("drover hook"))
            return true;
    return false;
}

} // namespace Hook
