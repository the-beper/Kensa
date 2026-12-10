// SPDX-FileCopyrightText: 2026 Kinefin contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>
#include <QPointer>
#include <QQuickWindow>
#include <qqmlintegration.h>

class QQuickItem;

// Return and Enter press the focused button as Space does: the key goes to the focused item first, and only when nothing accepts it does the button get a Space press. Buttons only (push, tool, round and the delegates that act as buttons): check boxes, switches and radio buttons stay on Space. A held key presses nothing again: its repeats go on as they are
class ReturnPressesButtons : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QQuickWindow *target READ target WRITE setTarget NOTIFY targetChanged FINAL)

  public:
    explicit ReturnPressesButtons(QObject *parent = nullptr);

    QQuickWindow *target() const;
    void setTarget(QQuickWindow *window);

    // A button that Return presses: an abstract button that is not a check box, a switch or a radio button (nor their delegates)
    static bool isPushButton(const QQuickItem *item);

  Q_SIGNALS:
    void targetChanged();

  protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

  private:
    QPointer<QQuickWindow> m_target;
    // Set while the key is delivered again from the filter, which then lets it through
    bool m_delivering = false;
};
