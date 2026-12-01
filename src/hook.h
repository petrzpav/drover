#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <QString>

// Agent hooks that bring an agent's questions and prompts to drover.
//
// Supported hook formats:
// - Claude Code: PreToolUse (AskUserQuestion), PermissionRequest, and Stop
//   (snake_case JSON, configured in ~/.claude/settings.json).
// - Antigravity CLI (agy): Stop (camelCase JSON, configured in
//   ~/.gemini/config/hooks.json).
//
// The hook hands the request to the running drover over a local socket and
// waits (for dialogs/permissions); drover answers with what the hook prints
// back, or with nothing, and the agent shows its own dialog as if drover
// weren't there.
//
// Hooks live in the agent's global config, so they run in every session,
// including ones no one watches (scripts, headless runs). They always fail
// open: no herdr pane, no drover, an unexpected input, drover going away —
// `drover hook` prints nothing and exits 0.
namespace Hook {

// The local socket drover listens on for questions.
QString serverName();

// Reads the hook input an agent gives on stdin and returns what to print
// on stdout (empty: let the agent ask itself). `env` is the hook's environment.
QByteArray run(const QByteArray &input, const QHash<QString, QString> &env, const QString &server = serverName(),
               int connectTimeout = 300);

// The request drover gets for a hook input, or an empty object when drover
// has nothing to do with it.
QJsonObject request(const QJsonObject &input, const QHash<QString, QString> &env);

// Extracts the last assistant text from an Antigravity CLI (agy) JSONL
// transcript, or empty if none is found.
QString lastAgyMessage(const QString &transcriptPath);

// Whether an agent's last message ends with a question to the user.
bool endsWithQuestion(const QString &message);
// Whether that question is answered with a yes: one question, not "which",
// "what", "how", nor "this or that".
bool yesNoQuestion(const QString &message);
// Markdown as it reads: links as their text, no emphasis or code marks.
QString plainText(const QString &markdown);
// The end of a message, about `limit` characters: its last paragraphs.
QString lastLines(const QString &message, int limit = 600);

// What the hook prints for an answer.
QJsonObject questionOutput(const QJsonObject &toolInput, const QStringList &answers);
QJsonObject allowOutput(const QJsonArray &permissions = {});
QJsonObject denyOutput(const QString &message, bool interrupt);

// Adds drover's hooks to a Claude settings file (or takes them out), keeping
// everything else in it. Returns an error message, or empty on success.
QString install(const QString &settingsFile);
QString uninstall(const QString &settingsFile);
// Whether the settings file has drover's hooks.
bool installed(const QString &settingsFile);

// Adds drover's Stop hook to an Antigravity CLI (agy) hooks.json file (or
// takes it out), keeping everything else in it.
QString installAgy(const QString &hooksFile);
QString uninstallAgy(const QString &hooksFile);
bool installedAgy(const QString &hooksFile);

// The command agents run; a missing drover makes it do nothing.
inline constexpr const char *command = "command -v drover >/dev/null 2>&1 && exec drover hook; exit 0";

} // namespace Hook
