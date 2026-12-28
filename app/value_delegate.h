// An editor for values in a tree.
#pragma once
#include <QComboBox>
#include <QLineEdit>
#include <QStyledItemDelegate>

constexpr int ChoicesRole = Qt::UserRole + 100;

// Offers the names of an enum, and leaves an open editor alone when the value changes.
class ValueDelegate : public QStyledItemDelegate {
public:
    // `role` gives the names, if there are any.
    explicit ValueDelegate(QObject *parent = nullptr, int role = ChoicesRole) : QStyledItemDelegate(parent), m_role(role) { }

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const QStringList names = index.data(m_role).toStringList();
        if (names.isEmpty())
            return QStyledItemDelegate::createEditor(parent, option, index);
        auto *box = new QComboBox(parent);
        box->setEditable(true); // numbers are fine as well
        box->setInsertPolicy(QComboBox::NoInsert);
        box->addItems(names);
        connect(box, &QComboBox::activated, this, [this, box] {
            auto *self = const_cast<ValueDelegate *>(this);
            emit self->commitData(box);
            emit self->closeEditor(box);
        });
        return box;
    }

    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        if (editor->property("filled").toBool())
            return;
        editor->setProperty("filled", true);
        if (auto *box = qobject_cast<QComboBox *>(editor)) {
            const QString text = index.data(Qt::EditRole).toString();
            box->setCurrentIndex(box->findText(text.section(QStringLiteral(" ("), 0, 0)));
            box->setEditText(text);
            box->lineEdit()->selectAll();
            return;
        }
        QStyledItemDelegate::setEditorData(editor, index);
    }

    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        const auto *box = qobject_cast<QComboBox *>(editor);
        const auto *line = qobject_cast<QLineEdit *>(editor);
        const QString text = box ? box->currentText() : line ? line->text() : QString();
        // Leaving the editor without a change must not write anything.
        if (box || (line && line->isModified()))
            if (text != index.data(Qt::EditRole).toString())
                model->setData(index, text, Qt::EditRole);
    }

private:
    int m_role;
};
