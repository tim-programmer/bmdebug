#include "app/code_lists.h"
#include "app/path_map.h"

#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QRegularExpression>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QTreeView>
#include <QVBoxLayout>

static constexpr int kFile = Qt::UserRole + 1, kLine = Qt::UserRole + 2;

CodeList::CodeList(const QStringList &headers, const QString &filterHint, QWidget *parent) : QWidget(parent)
{
    m_filter = new QLineEdit;
    m_filter->setAccessibleName(tr("Filter by %1").arg(headers.first().toLower()));
    m_filter->setPlaceholderText(filterHint);
    m_filter->setToolTip(tr("Press Enter to open the first match, Down to browse or Esc to clear the filter"));
    m_filter->setClearButtonEnabled(true);
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_note->setMargin(4);
    m_note->hide();
    m_model = new QStandardItemModel(this);
    m_model->setHorizontalHeaderLabels(headers);
    m_proxy = new QSortFilterProxyModel(this);
    m_proxy->setSourceModel(m_model);
    m_proxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_proxy->setSortCaseSensitivity(Qt::CaseInsensitive);
    m_proxy->setFilterKeyColumn(-1); // any of them
    m_view = new QTreeView;
    m_view->setModel(m_proxy);
    m_view->setRootIsDecorated(false);
    m_view->setUniformRowHeights(true);
    m_view->setAlternatingRowColors(true);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setSortingEnabled(true);
    m_view->sortByColumn(0, Qt::AscendingOrder);
    m_view->setColumnWidth(0, 180);
    auto *column = new QVBoxLayout(this);
    column->setContentsMargins(4, 4, 4, 4);
    column->addWidget(m_filter);
    column->addWidget(m_note);
    column->addWidget(m_view, 1);
    setNote(tr("Open an ELF to browse its functions and files."));
    connect(m_filter, &QLineEdit::textChanged, this, [this](const QString &text) {
        m_proxy->setFilterFixedString(text);
        if (m_model->rowCount())
            setNote({});
    });
    connect(m_view, &QTreeView::clicked, this, &CodeList::pick);
    m_filter->installEventFilter(this);
    m_view->installEventFilter(this);
}

void CodeList::pick(const QModelIndex &row)
{
    if (row.isValid())
        emit picked(row.siblingAtColumn(0));
}

bool CodeList::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            const QModelIndex current = m_view->currentIndex();
            pick(object == m_view && current.isValid() ? current : m_proxy->index(0, 0));
            return true;
        }
        if (key == Qt::Key_Escape && !m_filter->text().isEmpty()) {
            m_filter->clear();
            m_filter->setFocus();
            return true;
        }
        if (object == m_filter && key == Qt::Key_Down && m_proxy->rowCount()) {
            m_view->setFocus();
            m_view->setCurrentIndex(m_proxy->index(0, 0));
            return true;
        }
    }
    return QWidget::eventFilter(object, event);
}

void CodeList::setRows(const QList<QList<QStandardItem *>> &rows)
{
    m_proxy->setSourceModel(nullptr); // or it sorts anew for each row
    m_model->removeRows(0, m_model->rowCount());
    for (const auto &row : rows)
        m_model->appendRow(row);
    m_proxy->setSourceModel(m_model);
    m_view->setColumnWidth(0, 180);
}

void CodeList::setNote(const QString &text)
{
    const bool noMatch = m_model->rowCount() && !m_proxy->rowCount();
    m_note->setText(noMatch ? tr("No matches. Press Esc to clear the filter.") : text);
    m_note->setVisible(!m_note->text().isEmpty());
}

CodeLists::CodeLists(QObject *parent) : QObject(parent)
{
    m_functions = new CodeList({tr("Function"), tr("Defined in")}, tr("Filter, e.g. uart or main.c"));
    m_files = new CodeList({tr("File"), tr("Folder")}, tr("Filter, e.g. .c or drivers"));
    for (auto *list : {m_functions, m_files}) {
        connect(list, &CodeList::picked, this, [this](const QModelIndex &row) {
            const QString file = row.data(kFile).toString();
            if (file.isEmpty()) {
                emit message(tr("%1 has no debug info, so its source is not known.").arg(row.data().toString()));
                return;
            }
            const int line = row.data(kLine).toInt();
            // Of ns::Type::name(int) const, that is `name`.
            static const QRegularExpression last(QStringLiteral("([A-Za-z_~][A-Za-z_0-9]*)$"));
            const QString name = line ? last.match(row.data().toString().section(QLatin1Char('('), 0, 0)).captured(1) : QString();
            emit placeRequested(file, line, name);
        });
    }
    m_timer.setInterval(50);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        m_timer.stop();
        const auto index = m_loading.get();
        if (!m_wanted) // or it is of a program that is no longer the one
            fill(index);
        else
            load();
    });
}

void CodeLists::setProgram(const QString &elf)
{
    m_elf = elf;
    m_wanted = true;
    for (auto *list : {m_functions, m_files}) {
        list->setRows({});
        list->setNote(elf.isEmpty() ? QString() : tr("Reading the program…"));
    }
    load();
}

void CodeLists::setSeen(CodeList *list, bool seen)
{
    if (seen)
        m_seen << list;
    else
        m_seen.remove(list);
    load();
}

void CodeLists::load()
{
    if (!m_wanted || m_elf.isEmpty() || m_loading.valid() || m_seen.isEmpty())
        return;
    m_wanted = false;
    m_loading = std::async(std::launch::async, probe::readCodeIndex, m_elf.toStdString());
    m_timer.start();
}

void CodeLists::fill(const probe::CodeIndex &index)
{
    QList<QList<QStandardItem *>> rows;
    const QBrush grey = m_functions->palette().brush(QPalette::Disabled, QPalette::Text);
    for (const auto &f : index.functions) {
        const QString file = PathMap::tidy(QString::fromStdString(f.file));
        auto *name = new QStandardItem(QString::fromStdString(f.name));
        auto *place = new QStandardItem(file.isEmpty() ? tr("no debug info") : QStringLiteral("%1:%2").arg(PathMap::fileName(file)).arg(f.line));
        name->setData(file, kFile);
        name->setData(f.line, kLine);
        name->setToolTip(QStringLiteral("%1\n0x%2").arg(name->text(), QString::number(f.address, 16).rightJustified(8, QLatin1Char('0'))));
        place->setToolTip(file);
        if (file.isEmpty())
            for (auto *item : {name, place})
                item->setForeground(grey);
        rows << QList<QStandardItem *>{name, place};
    }
    m_functions->setRows(rows);
    m_functions->setNote(rows.isEmpty() ? tr("The ELF has no functions in its symbol table.") : QString());
    rows.clear();
    QSet<QString> seen;
    for (const auto &f : index.files) {
        const QString file = PathMap::tidy(QString::fromStdString(f));
        if (seen.contains(file))
            continue;
        seen << file;
        auto *name = new QStandardItem(PathMap::fileName(file));
        auto *folder = new QStandardItem(file.section(QLatin1Char('/'), 0, -2));
        name->setData(file, kFile);
        name->setToolTip(file);
        folder->setToolTip(file);
        rows << QList<QStandardItem *>{name, folder};
    }
    m_files->setRows(rows);
    m_files->setNote(rows.isEmpty() ? tr("The ELF has no debug info. Build with -g to see its source files.") : QString());
}
