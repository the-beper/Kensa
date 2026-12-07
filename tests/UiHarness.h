// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Shared harness of the UI tests (tests/test_ui_*.cpp): the real Main.qml of the application, loaded from the QML module offscreen. Any Qt warning fails a test except the known noise below, which is the same list as tests/shell_smoke.py: keep them in step
#pragma once

#include <KIconTheme>
#include <KLocalizedQmlContext>

#include <QApplication>
#include <QColor>
#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QQmlApplicationEngine>
#include <QQmlEngine>
#include <QQmlIncubator>
#include <QQmlListReference>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include "core/HostLauncher.h"
#include "core/SystemTotals.h"

#include <algorithm>
#include <cmath>
#include <memory>

// Qt's QTRY_* wait 5000 ms; these wait as long, scaled (kTimeoutScale below)
#undef QTRY_VERIFY
#undef QTRY_VERIFY2
#undef QTRY_COMPARE
#define QTRY_VERIFY(expr) QTRY_VERIFY_WITH_TIMEOUT((expr), scaled(5000))
#define QTRY_VERIFY2(expr, messageExpression)                                                      \
    QTRY_VERIFY2_WITH_TIMEOUT((expr), (messageExpression), scaled(5000))
#define QTRY_COMPARE(actual, expected) QTRY_COMPARE_WITH_TIMEOUT((actual), (expected), scaled(5000))

namespace {
// Every wait of the UI tests scales with KENSA_TEST_TIMEOUT_SCALE (integer 1 to 10, default 1): a CI runner is several times slower than a development machine
const int kTimeoutScale =
    std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);

inline int scaled(int ms)
{
    return ms * kTimeoutScale;
}

template <typename Predicate> bool qWaitForScaled(Predicate &&predicate, int timeoutMs = 5000)
{
    return QTest::qWaitFor(std::forward<Predicate>(predicate), scaled(timeoutMs));
}

QStringList gWarnings;
// The message handler may run on a QML thread
QMutex gWarningsMutex;
QtMessageHandler gPreviousHandler = nullptr;

// Messages that are not the app's behaviour, each with the reason it is tolerated; none so far
const QStringList kKnownNoise = {};

inline void collectWarnings(QtMsgType type, const QMessageLogContext &context,
                            const QString &message)
{
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
        bool noise = false;
        for (const QString &known : kKnownNoise)
            noise = noise || message.contains(known);
        if (!noise) {
            QMutexLocker locker(&gWarningsMutex);
            gWarnings.append(message);
        }
    }
    if (gPreviousHandler)
        gPreviousHandler(type, context, message);
}

// A translucent colour as it shows over an opaque one
inline QColor shownOver(const QColor &top, const QColor &bottom)
{
    const auto mix = [&top](double front, double back) {
        return front * top.alphaF() + back * (1 - top.alphaF());
    };
    return QColor::fromRgbF(mix(top.redF(), bottom.redF()), mix(top.greenF(), bottom.greenF()),
                            mix(top.blueF(), bottom.blueF()));
}

// The WCAG 2 contrast ratio of two opaque colours
inline double contrastRatio(const QColor &a, const QColor &b)
{
    const auto luminance = [](const QColor &colour) {
        const auto channel = [](double value) {
            return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * channel(colour.redF()) + 0.7152 * channel(colour.greenF())
               + 0.0722 * channel(colour.blueF());
    };
    const double first = luminance(a);
    const double second = luminance(b);
    return (std::max(first, second) + 0.05) / (std::min(first, second) + 0.05);
}

inline QList<QQuickItem *> allItems(QQuickItem *root)
{
    QList<QQuickItem *> items;
    if (!root)
        return items;
    items.append(root);
    for (QQuickItem *child : root->childItems())
        items.append(allItems(child));
    return items;
}

inline QRectF sceneRect(const QQuickItem *item)
{
    return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
}

// The window with the real Main.qml, which the engine owns
struct Ui {
    // Lets the engine finish creating the items of a page pushed a moment ago before it is torn down (Qt warns otherwise); the fixed wait is for a window that is already gone, where settle() returns at once
    ~Ui()
    {
        QTest::qWait(300);
        settle();
    }

    // Waits until no item is being created for a few polls in a row: a page replaced or a window closed while it was still being built leaves Qt with a creation it never finishes, and it warns about it when the engine goes
    void settle()
    {
        const QQmlIncubationController *incubation = engine.incubationController();
        QElapsedTimer timer;
        timer.start();
        int quiet = 0;
        while (quiet < 5 && timer.elapsed() < scaled(10000)) {
            QTest::qWait(20);
            quiet = incubation && incubation->incubatingObjectCount() > 0 ? 0 : quiet + 1;
        }
    }

    bool load(HostLauncher *launcher = nullptr) { return load(QVariantMap(), launcher); }

    // Loads Main.qml as src/main.cpp does, with the launcher it is given or one that never starts, and the other initial properties of Main that the command line sets (the development page); true when its window came up
    bool load(const QVariantMap &extra, HostLauncher *launcher = nullptr)
    {
        if (!launcher) {
            idleLauncher = std::make_unique<HostLauncher>(HostLauncher::Config{});
            launcher = idleLauncher.get();
        }
        // One call: a second one would replace the first map
        QVariantMap properties = extra;
        properties.insert(QStringLiteral("helper"), QVariant::fromValue(launcher));
        idleTotals = std::make_unique<SystemTotals>(launcher);
        properties.insert(QStringLiteral("totals"), QVariant::fromValue(idleTotals.get()));
        engine.setInitialProperties(properties);
        KLocalization::setupLocalizedContext(&engine);
        engine.loadFromModule(QStringLiteral("org.kde.kensa"), QStringLiteral("Main"));
        if (engine.rootObjects().isEmpty())
            return false;
        window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
        return window && QTest::qWaitForWindowExposed(window);
    }

    QQuickItem *item(const QString &objectName) const
    {
        for (QQuickItem *candidate : allItems(window->contentItem())) {
            if (candidate->objectName() == objectName)
                return candidate;
        }
        return nullptr;
    }

    // The page in front: the current page of the stack
    QQuickItem *currentPage() const
    {
        auto *stack = window->property("pageStack").value<QObject *>();
        return stack ? stack->property("currentItem").value<QQuickItem *>() : nullptr;
    }
    int stackDepth() const
    {
        auto *stack = window->property("pageStack").value<QObject *>();
        return stack ? stack->property("depth").toInt() : -1;
    }

    // The pages of the stack, first to last
    QList<QQuickItem *> stackPages() const
    {
        QList<QQuickItem *> pages;
        auto *stack = window->property("pageStack").value<QObject *>();
        if (!stack)
            return pages;
        const QQmlListReference items(stack, "items");
        for (qsizetype i = 0; items.isValid() && i < items.count(); ++i) {
            if (auto *page = qobject_cast<QQuickItem *>(items.at(i)))
                pages.append(page);
        }
        return pages;
    }

    // True for an item inside a page of the stack that is not the one in front
    bool inAnotherPage(const QQuickItem *item) const
    {
        const QList<QQuickItem *> pages = stackPages();
        for (const QQuickItem *parent = item; parent; parent = parent->parentItem()) {
            if (pages.contains(parent))
                return parent != currentPage();
        }
        return false;
    }

    // Where an item may lie: inside the window, except along an axis a Flickable above it scrolls
    bool insideWindow(const QQuickItem *item) const
    {
        const QRectF bounds(0, 0, window->width(), window->height());
        const QRectF rect = sceneRect(item);
        bool freeX = false;
        bool freeY = false;
        for (const QQuickItem *parent = item->parentItem(); parent; parent = parent->parentItem()) {
            if (!parent->inherits("QQuickFlickable"))
                continue;
            freeX = freeX || parent->property("contentWidth").toReal() > parent->width() + 1;
            freeY = freeY || parent->property("contentHeight").toReal() > parent->height() + 1;
        }
        const bool xOk =
            freeX || (rect.left() >= bounds.left() - 1 && rect.right() <= bounds.right() + 1);
        const bool yOk =
            freeY || (rect.top() >= bounds.top() - 1 && rect.bottom() <= bounds.bottom() + 1);
        return xOk && yOk;
    }

    // True when a clipping ancestor leaves nothing of the item to see
    static bool clippedAway(const QQuickItem *item)
    {
        QRectF visible = sceneRect(item);
        for (const QQuickItem *parent = item->parentItem(); parent; parent = parent->parentItem()) {
            if (!parent->clip())
                continue;
            visible = visible.intersected(sceneRect(parent));
            if (visible.width() <= 0 || visible.height() <= 0)
                return true;
        }
        return false;
    }

    static QString describe(const QQuickItem *item)
    {
        return QStringLiteral("%1 '%2' text='%3'")
            .arg(QString::fromLatin1(item->metaObject()->className()), item->objectName(),
                 item->property("text").toString());
    }

    // What is wrong with the layout now: another page showing beside the one in front, the page in front not filling the width of the window down to its bottom, a control outside the window. Empty when all is well
    QStringList layoutProblems() const
    {
        QStringList problems;
        const QRectF bounds(0, 0, window->width(), window->height());
        const QQuickItem *current = currentPage();
        if (!current)
            return {QStringLiteral("no page in front")};
        if (stackPages().size() != stackDepth())
            problems << QStringLiteral("the stack lists %1 pages for a depth of %2")
                            .arg(stackPages().size())
                            .arg(stackDepth());
        const QRectF front = sceneRect(current);
        if (front.left() > bounds.left() + 1 || front.right() < bounds.right() - 1
            || front.top() < bounds.top() - 1 || front.bottom() < bounds.bottom() - 1
            || front.bottom() > bounds.bottom() + 1)
            problems << QStringLiteral("front page %1 does not fill the window: x=%2 y=%3 "
                                       "width=%4 height=%5 window=%6x%7")
                            .arg(describe(current))
                            .arg(front.left())
                            .arg(front.top())
                            .arg(front.width())
                            .arg(front.height())
                            .arg(bounds.width())
                            .arg(bounds.height());
        for (const QQuickItem *page : stackPages()) {
            if (page == current || !page->isVisible() || clippedAway(page))
                continue;
            if (sceneRect(page).intersected(bounds).width() > 1)
                problems << QStringLiteral("another page shows: %1").arg(describe(page));
        }
        for (QQuickItem *candidate : allItems(window->contentItem())) {
            const bool control = candidate->inherits("QQuickAbstractButton")
                                 || candidate->inherits("QQuickTextInput")
                                 || candidate->inherits("QQuickFlickable");
            if (!control || !candidate->isVisible() || candidate->width() <= 0
                || candidate->height() <= 0 || inAnotherPage(candidate) || clippedAway(candidate))
                continue;
            if (!insideWindow(candidate))
                problems << QStringLiteral("outside the window: %1").arg(describe(candidate));
        }
        return problems;
    }

    // The window reports its new size before the scene takes it on the resize event: the wait is for the scene
    bool opensWindowOfSize(int width, int height)
    {
        window->resize(width, height);
        return qWaitForScaled(
            [this, width, height] {
                return window->width() == width && window->contentItem()->width() == width
                       && window->contentItem()->height() == height;
            },
            3000);
    }

    // Outlives the engine, which uses it until it is gone
    std::unique_ptr<HostLauncher> idleLauncher;
    std::unique_ptr<SystemTotals> idleTotals;
    QQmlApplicationEngine engine;
    QQuickWindow *window = nullptr;
};

// A label or a read-only text area (Kirigami's SelectableLabel) with something in it
inline bool showsText(const QQuickItem *item)
{
    return (item->inherits("QQuickText") || item->inherits("QQuickTextEdit"))
           && !item->property("text").toString().isEmpty();
}

// True when a Flickable above the item scrolls sideways, so the item may lie beyond its sides
inline bool scrollsSideways(const QQuickItem *item)
{
    for (const QQuickItem *parent = item->parentItem(); parent; parent = parent->parentItem()) {
        if (parent->inherits("QQuickFlickable")
            && parent->property("contentWidth").toReal() > parent->width() + 1)
            return true;
    }
    return false;
}

// What is wrong with the widths of the page in front, besides the layout problems every page is checked for: a text of the page that reaches into the page's side padding or past it. Empty when all is well
inline QStringList pageWidthProblems(const Ui &ui)
{
    QStringList problems = ui.layoutProblems();
    QQuickItem *page = ui.currentPage();
    if (!page)
        return problems;
    const QRectF room = sceneRect(page).adjusted(page->property("leftPadding").toReal(), 0,
                                                 -page->property("rightPadding").toReal(), 0);
    for (QQuickItem *candidate : allItems(page)) {
        if (!showsText(candidate) || !candidate->isVisible() || Ui::clippedAway(candidate)
            || scrollsSideways(candidate))
            continue;
        const QRectF rect = sceneRect(candidate);
        if (rect.left() < room.left() - 1 || rect.right() > room.right() + 1)
            problems << QStringLiteral("%1 spans x=%2 to %3, the page's room is %4 to %5")
                            .arg(Ui::describe(candidate))
                            .arg(rect.left())
                            .arg(rect.right())
                            .arg(room.left())
                            .arg(room.right());
    }
    return problems;
}
} // namespace

// The base of every UI test class: an area class defines none of these four slots (they are not virtual, its own would hide them), and its file is the only one of its executable to include this header and ends with moc_UiHarness.cpp and its own .moc
class UiTestCase : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void initTestCase() { gPreviousHandler = qInstallMessageHandler(collectWarnings); }
    void cleanupTestCase() { qInstallMessageHandler(gPreviousHandler); }

    void init()
    {
        {
            QMutexLocker locker(&gWarningsMutex);
            gWarnings.clear();
        }
        m_home = std::make_unique<QTemporaryDir>();
        QVERIFY(m_home->isValid());
        qputenv("XDG_DATA_HOME", m_home->filePath(QStringLiteral("data")).toUtf8());
        qputenv("XDG_CACHE_HOME", m_home->filePath(QStringLiteral("cache")).toUtf8());
        qputenv("XDG_CONFIG_HOME", m_home->filePath(QStringLiteral("config")).toUtf8());
    }

    void cleanup()
    {
        // Every test ends with a clean log: a QML warning is a bug
        QMutexLocker locker(&gWarningsMutex);
        QVERIFY2(gWarnings.isEmpty(), qPrintable(gWarnings.join(QLatin1Char('\n'))));
        m_home.reset();
    }

  protected:
    std::unique_ptr<QTemporaryDir> m_home;
};

// Same icon theme, application class and Quick Controls style as src/main.cpp, so the tests run on the style the app ships
template <typename Test> int runUiTests(int argc, char *argv[])
{
    QCoreApplication::setAttribute(Qt::AA_Use96Dpi, true);
    KIconTheme::initTheme();
    QApplication app(argc, argv);
    if (qEnvironmentVariableIsEmpty("QT_QUICK_CONTROLS_STYLE")) {
        QQuickStyle::setStyle(QStringLiteral("org.kde.desktop"));
        // Inferred: name() only echoes the request, so the module is looked for in the import paths
        const QStringList paths = QQmlEngine().importPathList();
        const bool installed = std::any_of(paths.cbegin(), paths.cend(), [](const QString &path) {
            return QFile::exists(path + QStringLiteral("/org/kde/desktop/qmldir"));
        });
        if (QQuickStyle::name() != QLatin1String("org.kde.desktop") || !installed) {
            qCritical("The Quick Controls style org.kde.desktop is not installed (searched: %s)",
                      qPrintable(paths.join(QLatin1Char(' '))));
            return 1;
        }
    }
    Test test;
    return QTest::qExec(&test, argc, argv);
}
