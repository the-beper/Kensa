// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// A source scan of the QML files for the two places where Qt reads a text as rich text whatever its source: the attached tooltip of a control and the texts of a placeholder message. Text from other processes (names, command lines, paths) must not reach either, so each text there is a translated string or one of the bindings below that were read and found to be the application's own
#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QSet>
#include <QtTest>

namespace {
// A translation of a literal and nothing else: `KI18n.i18n("text")`, `KI18n.i18nc("context", "text")` and their plural forms with a count, or a choice between such calls under a condition that is a property or a comparison. A call with an argument that is not a literal (a name, a title) is not one: plain i18n does not escape what it is given, and the result would be read as rich text
bool isTranslation(const QString &value)
{
    // A double quoted string literal
    static const QString literal = QStringLiteral("\"(?:[^\"\\\\]|\\\\.)*\"");
    static const QString call =
        QStringLiteral("(?:KI18n\\.i18nc?\\(\\s*%1(?:\\s*,\\s*%1)*\\s*\\)"
                       "|KI18n\\.i18nc?p\\(\\s*%1(?:\\s*,\\s*%1)*\\s*,\\s*[A-Za-z0-9_.?]+\\s*\\))")
            .arg(literal);
    static const QString condition =
        QStringLiteral("(?:[A-Za-z0-9_.!&|=<>\\s]|\\?\\.|\"[A-Za-z0-9_]*\")+");
    // A branch is a call or the empty text; a chain of choices ends in a branch
    static const QString branch = QStringLiteral("(?:%1|\"\")").arg(call);
    static const QRegularExpression pure(
        QStringLiteral("\\A(?:%1|(?:%2\\?\\s*%3\\s*:\\s*)+%3)\\z").arg(call, condition, branch));
    return pure.match(value.trimmed()).hasMatch();
}

// Tooltip bindings that are not a translation call or the control's own translated `text`, with what they bind: the application's own strings, checked by hand, each matched as a whole as {file name, binding}
const QList<std::pair<QString, QString>> &knownTooltipBindings()
{
    static const QList<std::pair<QString, QString>> known;
    return known;
}

// Label texts that are not a translation call and are not plain text, with what they bind: functions of the window that return one of its own translated strings, as {file name, binding}
const QList<std::pair<QString, QString>> &knownLabelBindings()
{
    static const QList<std::pair<QString, QString>> known = {
        {QStringLiteral("Main.qml"), QStringLiteral("window.stateText")},
    };
    return known;
}

// Placeholder texts that are properties of the page, each a translated string chosen by the page
const QStringList &knownPlaceholderBindings()
{
    static const QStringList known;
    return known;
}

struct Frame {
    QString type;
    // The value of `text:` and of `explanation:` set in this object, and where
    QString text;
    QString explanation;
    QString textFormat;
    int textLine = 0;
    int explanationLine = 0;
    QList<std::pair<int, QString>> tooltips;
    // A property whose value is a block ("text: {"): the lines of `return` it holds
    QString blockProperty;
    QStringList blockReturns;
    int blockLine = 0;
};

// The code of a line without its strings and its comment, for counting braces
QString codeOf(QString line)
{
    static const QRegularExpression doubleQuoted(QStringLiteral("\"(?:\\\\.|[^\"\\\\])*\""));
    static const QRegularExpression singleQuoted(QStringLiteral("'(?:\\\\.|[^'\\\\])*'"));
    static const QRegularExpression comment(QStringLiteral("//.*"));
    line.replace(doubleQuoted, QStringLiteral("\"\""));
    line.replace(singleQuoted, QStringLiteral("''"));
    line.remove(comment);
    return line;
}

QString shortValue(const QString &value)
{
    return value.left(60);
}

struct Findings {
    QStringList problems;
    // The placeholder messages the scan read, so that a scan that recognises none cannot pass
    int placeholders = 0;
};

void scanFile(const QString &name, const QStringList &lines, Findings &findings)
{
    static const QRegularExpression typeBeforeBrace(
        QStringLiteral("([A-Za-z_][A-Za-z0-9_.]*)\\s*\\{\\s*$"));
    static const QRegularExpression textProperty(QStringLiteral("^\\s*text\\s*:\\s*(.*)$"));
    static const QRegularExpression textFormatProperty(
        QStringLiteral("^\\s*textFormat\\s*:\\s*(.*)$"));
    static const QRegularExpression explanationProperty(
        QStringLiteral("^\\s*explanation\\s*:\\s*(.*)$"));
    // The tooltip of a control or of an action, as an assignment at the start of a line
    static const QRegularExpression tooltipProperty(
        QStringLiteral("^\\s*(?:(?:[A-Za-z0-9]+\\.)*ToolTip\\.text|tooltip)\\s*:\\s*(.*)$"));
    static const QRegularExpression returnStatement(QStringLiteral("^\\s*return\\s+(.*)$"));
    QList<Frame> stack;
    for (int index = 0; index < lines.size(); ++index) {
        const QString &raw = lines.at(index);
        const QString code = codeOf(raw);
        const int number = index + 1;
        if (!stack.isEmpty()) {
            Frame &top = stack.last();
            if (const auto match = textProperty.match(raw); match.hasMatch()) {
                top.text = match.captured(1).trimmed();
                // A choice that goes on at the start of the next lines (`: other` or `? other`)
                for (int next = index + 1; next < lines.size(); ++next) {
                    const QString more = lines.at(next).trimmed();
                    if (!more.startsWith(QLatin1Char(':')) && !more.startsWith(QLatin1Char('?')))
                        break;
                    top.text += QLatin1Char(' ') + more;
                }
                top.textLine = number;
                if (top.text == QLatin1String("{")) {
                    top.blockProperty = QStringLiteral("text");
                    top.blockLine = number;
                }
            } else if (const auto formatMatch = textFormatProperty.match(raw);
                       formatMatch.hasMatch()) {
                top.textFormat = formatMatch.captured(1).trimmed();
            } else if (const auto explanationMatch = explanationProperty.match(raw);
                       explanationMatch.hasMatch()) {
                top.explanation = explanationMatch.captured(1).trimmed();
                top.explanationLine = number;
                if (top.explanation == QLatin1String("{")) {
                    top.blockProperty = QStringLiteral("explanation");
                    top.blockLine = number;
                }
            } else if (const auto tooltipMatch = tooltipProperty.match(raw);
                       tooltipMatch.hasMatch()) {
                top.tooltips.append({number, tooltipMatch.captured(1).trimmed()});
            }
            // A `return` inside the block of a property belongs to that property, however deep in the block it is
            if (const auto match = returnStatement.match(raw); match.hasMatch()) {
                for (qsizetype depth = stack.size() - 1; depth >= 0; --depth) {
                    if (!stack.at(depth).blockProperty.isEmpty()) {
                        stack[depth].blockReturns.append(match.captured(1).trimmed().chopped(
                            match.captured(1).trimmed().endsWith(QLatin1Char(';')) ? 1 : 0));
                        break;
                    }
                }
            }
        }
        for (qsizetype i = 0; i < code.size(); ++i) {
            if (code.at(i) == QLatin1Char('{')) {
                Frame frame;
                if (const auto match = typeBeforeBrace.match(code.left(i + 1)); match.hasMatch())
                    frame.type = match.captured(1);
                stack.append(frame);
            } else if (code.at(i) == QLatin1Char('}') && !stack.isEmpty()) {
                Frame done = stack.takeLast();
                // A ToolTip object of its own (PlainToolTip is plain text by its make)
                if (done.type.endsWith(QLatin1String("ToolTip"))
                    && !done.type.endsWith(QLatin1String("PlainToolTip")) && !done.text.isEmpty())
                    done.tooltips.append({done.textLine, done.text});
                const auto where = [&](int line) {
                    return QStringLiteral("%1:%2").arg(name).arg(line);
                };
                for (const auto &[line, value] : done.tooltips) {
                    if (isTranslation(value))
                        continue;
                    bool known = false;
                    for (const auto &[file, binding] : knownTooltipBindings())
                        known = known || (name == file && value == binding);
                    // The control's own text, which is a translation call
                    known = known || (value == QLatin1String("text") && isTranslation(done.text));
                    if (!known)
                        findings.problems << QStringLiteral("%1 binds a tooltip to `%2`")
                                                 .arg(where(line), shortValue(value));
                }
                // A label shows its text as plain text, unless it is a translation: a name or a command line from another process must not be read as markup (Text.AutoText takes rich text for anything that looks like it)
                if (done.type.endsWith(QLatin1String("Label")) && !done.text.isEmpty()
                    && !isTranslation(done.text)
                    && done.textFormat != QLatin1String("Text.PlainText")
                    && !knownLabelBindings().contains({name, done.text}))
                    findings.problems
                        << QStringLiteral("%1 binds a label to `%2` without Text.PlainText")
                               .arg(where(done.textLine), shortValue(done.text));
                if (done.type.endsWith(QLatin1String("PlaceholderMessage"))) {
                    ++findings.placeholders;
                    const auto check = [&](const QString &property, const QString &value, int line,
                                           const QStringList &returns) {
                        if (value.isEmpty() || isTranslation(value))
                            return;
                        if (value == QLatin1String("{")) {
                            for (const QString &returned : returns) {
                                if (!isTranslation(returned))
                                    findings.problems
                                        << QStringLiteral(
                                               "%1 returns `%2` for the %3 of a placeholder")
                                               .arg(where(line), shortValue(returned), property);
                            }
                            return;
                        }
                        if (knownPlaceholderBindings().contains(value))
                            return;
                        findings.problems
                            << QStringLiteral("%1 binds the %2 of a placeholder to `%3`")
                                   .arg(where(line), property, shortValue(value));
                    };
                    check(QStringLiteral("text"), done.text, done.textLine,
                          done.blockProperty == QLatin1String("text") ? done.blockReturns
                                                                      : QStringList());
                    check(QStringLiteral("explanation"), done.explanation, done.explanationLine,
                          done.blockProperty == QLatin1String("explanation") ? done.blockReturns
                                                                             : QStringList());
                }
            }
        }
    }
}
} // namespace

class TestQmlTextSources : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void tooltipsAndPlaceholdersCarryOnlyTheApplicationsOwnText()
    {
        const QDir directory(QStringLiteral(KENSA_SOURCE_DIR "/src/qml"));
        const QStringList files = directory.entryList({QStringLiteral("*.qml")}, QDir::Files);
        QVERIFY2(files.contains(QStringLiteral("Main.qml")), "the QML sources were not found");
        Findings findings;
        for (const QString &name : files) {
            QFile file(directory.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            scanFile(name, QString::fromUtf8(file.readAll()).split(QLatin1Char('\n')), findings);
        }
        QVERIFY2(findings.problems.isEmpty(),
                 qPrintable(findings.problems.join(QLatin1Char('\n'))));
        QVERIFY2(findings.placeholders > 0, "the scan found no placeholder message in Main.qml");
    }

    // The scan above passes only if this one can fail: a name, a translation with an argument and a model role, each where Qt reads rich text
    void textFromOutsideIsFound()
    {
        const QStringList lines = {
            QStringLiteral("Kirigami.PlaceholderMessage {"),
            QStringLiteral("    text: someName"),
            QStringLiteral("    explanation: KI18n.i18n(\"Owned by %1\", model.user)"),
            QStringLiteral("}"),
            QStringLiteral("QQC2.Button {"),
            QStringLiteral("    text: KI18n.i18nc(\"@action:button\", \"Open\")"),
            QStringLiteral("    QQC2.ToolTip.text: model.name"),
            QStringLiteral("}"),
            QStringLiteral("QQC2.Button {"),
            QStringLiteral("    text: KI18n.i18nc(\"@action:button\", \"Close\")"),
            QStringLiteral("    QQC2.ToolTip.text: text"),
            QStringLiteral("}"),
            QStringLiteral("QQC2.Label {"),
            QStringLiteral("    text: cell.model.display"),
            QStringLiteral("}"),
            QStringLiteral("QQC2.Label {"),
            QStringLiteral("    text: cell.model.display"),
            QStringLiteral("    textFormat: Text.PlainText"),
            QStringLiteral("}"),
        };
        Findings findings;
        scanFile(QStringLiteral("Bad.qml"), lines, findings);
        QCOMPARE(findings.placeholders, 1);
        const QStringList expected = {
            QStringLiteral("Bad.qml:7 binds a tooltip to `model.name`"),
            QStringLiteral(
                "Bad.qml:14 binds a label to `cell.model.display` without Text.PlainText"),
            QStringLiteral("Bad.qml:2 binds the text of a placeholder to `someName`"),
            QStringLiteral(
                "Bad.qml:3 binds the explanation of a placeholder to `KI18n.i18n(\"Owned "
                "by %1\", model.user)`"),
        };
        QCOMPARE(QSet<QString>(findings.problems.cbegin(), findings.problems.cend()),
                 QSet<QString>(expected.cbegin(), expected.cend()));
    }
};

QTEST_APPLESS_MAIN(TestQmlTextSources)
#include "test_qml_text_sources.moc"
