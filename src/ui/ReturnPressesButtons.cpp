// SPDX-FileCopyrightText: 2026 Kinefin contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ReturnPressesButtons.h"

#include <QCoreApplication>
#include <QKeyEvent>
#include <QQuickItem>
#include <utility>

namespace {
// Whether the item is, or sits in, the header or the footer of the item view
bool inHeaderOrFooter(const QQuickItem *view, const QQuickItem *item)
{
    for (const char *name : {"headerItem", "footerItem"}) {
        const auto *part = view->property(name).value<QQuickItem *>();
        if (part && (part == item || part->isAncestorOf(item)))
            return true;
    }
    return false;
}

// An ancestor of the button that would take Return for itself without using it on the button: a scroll view, a flickable or a page, and a list or a grid the button is not a row of (its header or its footer: the list's Return opens its current row, which is another item). A list whose row holds the button keeps Return, as it may pick that row its own way
bool holdsBackReturn(const QQuickItem *ancestor, const QQuickItem *button)
{
    // A table or tree view is held like a list: a TreeViewDelegate is an abstract button that acts on its row
    if (ancestor->inherits("QQuickItemView") || ancestor->inherits("QQuickTableView"))
        return inHeaderOrFooter(ancestor, button);
    return ancestor->inherits("QQuickFlickable") || ancestor->inherits("QQuickScrollView")
           || ancestor->inherits("QQuickPage");
}

// Holds the key back at the first ancestor of the button that holdsBackReturn() names while it lives: a press accepted before that was used, one that reaches it was not
class AncestorReturnGuard final : public QObject {
  public:
    AncestorReturnGuard(QQuickItem *button, int key) : m_key(key)
    {
        for (QQuickItem *item = button->parentItem(); item; item = item->parentItem()) {
            if (holdsBackReturn(item, button)) {
                item->installEventFilter(this);
                m_filtered.append(item);
            }
        }
    }
    ~AncestorReturnGuard() override
    {
        for (const QPointer<QQuickItem> &item : std::as_const(m_filtered)) {
            if (item)
                item->removeEventFilter(this);
        }
    }
    bool stopped() const { return m_stopped; }

  protected:
    bool eventFilter(QObject *, QEvent *event) override
    {
        if (m_stopped || event->type() != QEvent::KeyPress
            || static_cast<QKeyEvent *>(event)->key() != m_key)
            return false;
        m_stopped = true;
        return true;
    }

  private:
    int m_key;
    QList<QPointer<QQuickItem>> m_filtered;
    bool m_stopped = false;
};
} // namespace

ReturnPressesButtons::ReturnPressesButtons(QObject *parent) : QObject(parent) {}

QQuickWindow *ReturnPressesButtons::target() const
{
    return m_target;
}

void ReturnPressesButtons::setTarget(QQuickWindow *window)
{
    if (m_target == window)
        return;
    if (m_target)
        m_target->removeEventFilter(this);
    m_target = window;
    if (m_target)
        m_target->installEventFilter(this);
    Q_EMIT targetChanged();
}

bool ReturnPressesButtons::isPushButton(const QQuickItem *item)
{
    if (!item || !item->inherits("QQuickAbstractButton"))
        return false;
    // A checkable button counts as a check box, as in the HIG
    if (item->property("checkable").toBool())
        return false;
    // Space checks these, as in Plasma and in the browser: Return leaves them alone
    for (const char *toggle :
         {"QQuickCheckBox", "QQuickSwitch", "QQuickRadioButton", "QQuickCheckDelegate",
          "QQuickSwitchDelegate", "QQuickRadioDelegate"}) {
        if (item->inherits(toggle))
            return false;
    }
    return true;
}

bool ReturnPressesButtons::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != m_target || m_delivering || event->type() != QEvent::KeyPress)
        return false;
    auto *key = static_cast<QKeyEvent *>(event);
    if (key->key() != Qt::Key_Return && key->key() != Qt::Key_Enter)
        return false;
    // Only the bare key (the keypad's Enter carries the keypad modifier): Ctrl+Return and the like keep their own meaning
    if ((key->modifiers() & ~Qt::KeypadModifier) != Qt::NoModifier)
        return false;
    const QPointer<QQuickItem> focus = m_target->activeFocusItem();
    if (!isPushButton(focus))
        return false;
    // A held key goes on as it is: the press that started it already pressed the button
    if (key->isAutoRepeat())
        return false;

    // The key goes to the focused button first, as it would without this filter; accepted only by a receiver that took it
    QKeyEvent press(QEvent::KeyPress, key->key(), key->modifiers(), key->nativeScanCode(),
                    key->nativeVirtualKey(), key->nativeModifiers(), key->text(), false,
                    key->count(), key->device());
    press.setAccepted(false);
    bool stopped = false;
    m_delivering = true;
    {
        AncestorReturnGuard guard(focus, key->key());
        QCoreApplication::sendEvent(m_target, &press);
        stopped = guard.stopped();
    }
    m_delivering = false;
    if ((press.isAccepted() && !stopped) || !focus || !m_target
        || m_target->activeFocusItem() != focus)
        return true;

    // Nobody used it: the button gets a Space press and release, and only the button, so a list or a page behind it never takes the Space
    QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier, QStringLiteral(" "));
    space.setAccepted(false);
    QCoreApplication::sendEvent(focus, &space);
    if (focus) {
        QKeyEvent up(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier, QStringLiteral(" "));
        QCoreApplication::sendEvent(focus, &up);
    }
    return true;
}
