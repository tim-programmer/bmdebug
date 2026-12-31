#include "app/source_view.h"
#include "app/axes.h"

#include <QComboBox>
#include <QCompleter>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QToolButton>
#include <QPushButton>
#include <QFontDatabase>
#include <QHelpEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QRegularExpression>
#include <QTabWidget>
#include <QTextBlock>
#include <QToolTip>
#include <QVBoxLayout>

#ifdef HAVE_SYNTAX_HIGHLIGHTING
#include <KSyntaxHighlighting/Definition>
#include <KSyntaxHighlighting/Repository>
#include <KSyntaxHighlighting/SyntaxHighlighter>
#include <KSyntaxHighlighting/Theme>
#endif

class SourceMargin : public QWidget {
public:
    explicit SourceMargin(SourceEdit *edit) : QWidget(edit), m_edit(edit) { setCursor(Qt::PointingHandCursor); }

protected:
    void paintEvent(QPaintEvent *e) override { m_edit->paintMargin(e); }
    void mousePressEvent(QMouseEvent *e) override
    {
        const int line = m_edit->lineAt(e->position().toPoint().y());
        if (line > 0 && e->button() == Qt::LeftButton)
            emit m_edit->marginClicked(line);
    }
    void contextMenuEvent(QContextMenuEvent *e) override
    {
        if (const int line = m_edit->lineAt(e->pos().y()); line > 0)
            emit m_edit->marginMenu(line, e->globalPos());
    }
    void wheelEvent(QWheelEvent *e) override { QCoreApplication::sendEvent(m_edit->viewport(), e); }

private:
    SourceEdit *m_edit;
};

SourceEdit::SourceEdit(const QString &path, QWidget *parent) : QPlainTextEdit(parent), m_path(path)
{
    setReadOnly(true);
    viewport()->setMouseTracking(true);
    setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    setLineWrapMode(NoWrap);
    setFrameShape(NoFrame);
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    setTabStopDistance(4 * QFontMetricsF(font()).horizontalAdvance(QLatin1Char(' ')));
    m_margin = new SourceMargin(this);
    connect(this, &QPlainTextEdit::blockCountChanged, this, &SourceEdit::updateMargin);
    connect(this, &QPlainTextEdit::updateRequest, this, [this](const QRect &rect, int dy) {
        dy ? m_margin->scroll(0, dy) : m_margin->update(0, rect.y(), m_margin->width(), rect.height());
    });
    highlight();
    updateMargin();
}

void SourceEdit::highlight()
{
#ifdef HAVE_SYNTAX_HIGHLIGHTING
    static KSyntaxHighlighting::Repository repository;
    [[maybe_unused]] static const bool ours = (repository.addCustomSearchPath(":/bmdebug"), true); // app/syntax
    auto *h = static_cast<KSyntaxHighlighting::SyntaxHighlighter *>(m_highlighter);
    if (!h) {
        h = new KSyntaxHighlighting::SyntaxHighlighter(document());
        m_highlighter = h;
        h->setDefinition(repository.definitionForFileName(m_path));
    }
    h->setTheme(repository.themeForPalette(palette()));
    h->rehighlight();
#endif
}

void SourceEdit::setCodeLines(const QSet<int> &lines)
{
    m_code = lines;
    m_margin->update();
}

void SourceEdit::setMarks(const QHash<int, Mark> &marks)
{
    m_marks = marks;
    m_margin->update();
}

void SourceEdit::setCurrentLine(int line, bool top)
{
    m_current = line;
    m_top = top;
    QList<QTextEdit::ExtraSelection> selections;
    if (line > 0) {
        QTextEdit::ExtraSelection s;
        s.format.setBackground(axes::mix(palette().color(QPalette::Base), palette().color(QPalette::Highlight), top ? 0.3 : 0.15));
        s.format.setProperty(QTextFormat::FullWidthSelection, true);
        s.cursor = QTextCursor(document()->findBlockByNumber(line - 1));
        selections << s;
    }
    setExtraSelections(selections);
    m_margin->update();
}

void SourceEdit::showLine(int line)
{
    const QTextBlock block = document()->findBlockByNumber(line - 1);
    if (!block.isValid())
        return;
    setTextCursor(QTextCursor(block));
    // Leave the view alone if the line is comfortably in it already.
    const QRectF r = blockBoundingGeometry(block).translated(contentOffset());
    if (r.top() < r.height() || r.bottom() > viewport()->height() - 2 * r.height())
        centerCursor();
}

void SourceEdit::updateMargin()
{
    const QFontMetrics fm(font());
    const int digits = std::max(3, int(QString::number(blockCount()).size()));
    const int width = fm.height() + 6 + digits * fm.horizontalAdvance(QLatin1Char('9')) + 8;
    setViewportMargins(width, 0, 0, 0);
    const QRect r = contentsRect();
    m_margin->setGeometry(r.left(), r.top(), width, r.height());
}

void SourceEdit::resizeEvent(QResizeEvent *event)
{
    QPlainTextEdit::resizeEvent(event);
    updateMargin();
}

void SourceEdit::changeEvent(QEvent *event)
{
    QPlainTextEdit::changeEvent(event);
    if (event->type() == QEvent::PaletteChange && m_margin) {
        highlight();
        setCurrentLine(m_current, m_top);
    }
}

QRect SourceEdit::marginRect(int line) const
{
    const QTextBlock block = document()->findBlockByNumber(line - 1);
    const QRectF r = blockBoundingGeometry(block).translated(contentOffset());
    return {0, int(r.top()), m_margin->width(), int(r.height())};
}

int SourceEdit::lineAt(int y) const
{
    const QTextBlock block = cursorForPosition({0, y}).block();
    return marginRect(block.blockNumber() + 1).contains(1, y) ? block.blockNumber() + 1 : 0;
}

void SourceEdit::paintMargin(QPaintEvent *event)
{
    QPainter p(m_margin);
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    p.fillRect(event->rect(), axes::mix(base, ink, 0.05));
    p.setFont(font());
    p.setRenderHint(QPainter::Antialiasing);
    const QColor red(0xd0, 0x3b, 0x3b);
    for (QTextBlock b = firstVisibleBlock(); b.isValid(); b = b.next()) {
        const int line = b.blockNumber() + 1;
        const QRect r = marginRect(line);
        if (r.top() > event->rect().bottom())
            break;
        // Lines without code are faint: a breakpoint there moves down to the next one with code.
        p.setPen(axes::mix(base, ink, m_code.isEmpty() || m_code.contains(line) ? 0.8 : 0.35));
        p.drawText(r.adjusted(0, 0, -6, 0), Qt::AlignRight | Qt::AlignVCenter, QString::number(line));

        const QPointF c(r.height() / 2.0 + 2, r.center().y() + 0.5);
        const double radius = r.height() * 0.32;
        if (const auto mark = m_marks.constFind(line); mark != m_marks.constEnd()) {
            p.setPen(QPen(red, 1.5));
            p.setBrush(*mark == Mark::Off ? QBrush(Qt::NoBrush) : QBrush(red));
            if (*mark == Mark::Log) // does not stop, so it looks unlike one that does
                p.drawPolygon(QPolygonF{{c.x() - radius * 1.2, c.y()}, {c.x(), c.y() - radius * 1.2}, {c.x() + radius * 1.2, c.y()}, {c.x(), c.y() + radius * 1.2}});
            else
                p.drawEllipse(c, radius, radius);
            if (*mark == Mark::Conditional) {
                p.setPen(Qt::white);
                p.drawText(QRectF(c.x() - radius, r.top(), 2 * radius, r.height()), Qt::AlignCenter, QStringLiteral("?"));
            }
        }
        if (line == m_current) {
            const double w = radius * 0.9;
            QPolygonF arrow{{c.x() - w, c.y() - w}, {c.x() + w * 1.2, c.y()}, {c.x() - w, c.y() + w}};
            p.setPen(QPen(ink, 1));
            p.setBrush(m_top ? QBrush(QColor(0xfa, 0xb2, 0x19)) : QBrush(base));
            p.drawPolygon(arrow);
        }
    }
}

// The variable at a position, with the members before it: for "gains" in "motor->gains.kp",
// that is "motor->gains". Inside a selection, it is the selected text.
QString SourceEdit::expressionAt(const QTextCursor &cursor) const
{
    if (const QTextCursor s = textCursor(); s.hasSelection() && cursor.position() >= s.selectionStart() &&
                                            cursor.position() <= s.selectionEnd()) {
        const QString text = s.selectedText();
        return text.size() < 200 && !text.contains(QChar::ParagraphSeparator) ? text.trimmed() : QString();
    }
    const QString text = cursor.block().text();
    static const QRegularExpression path(QStringLiteral(
        R"([A-Za-z_]\w*(?:\s*\[\s*\w+\s*\])*(?:\s*(?:\.|->|::)\s*[A-Za-z_]\w*(?:\s*\[\s*\w+\s*\])*)*)"));
    static const QRegularExpression word(QStringLiteral(R"([A-Za-z_]\w*)"));
    const int at = cursor.positionInBlock();
    for (auto it = path.globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        if (at < m.capturedStart() || at > m.capturedEnd())
            continue;
        for (auto w = word.globalMatch(text, m.capturedStart()); w.hasNext();) {
            const auto part = w.next();
            if (at <= part.capturedEnd()) {
                if (at < part.capturedStart()) // on an operator or bracket
                    return m.captured();
                // An index is a variable of its own.
                const QString before = text.mid(m.capturedStart(), part.capturedStart() - m.capturedStart());
                return before.count(QLatin1Char('[')) > before.count(QLatin1Char(']')) ? part.captured()
                                                                                       : before + part.captured();
            }
        }
        return m.captured();
    }
    return {};
}

bool SourceEdit::viewportEvent(QEvent *event)
{
    if (event->type() == QEvent::ToolTip) {
        const auto *help = static_cast<QHelpEvent *>(event);
        const QString expression = expressionAt(help->pos());
        if (expression.isEmpty())
            QToolTip::hideText();
        else
            emit hovered(expression, help->globalPos());
        return true;
    }
    return QPlainTextEdit::viewportEvent(event);
}

void SourceEdit::contextMenuEvent(QContextMenuEvent *event)
{
    emit wordMenu(expressionAt(event->pos()), cursorForPosition(event->pos()).blockNumber() + 1, event->globalPos());
}

// With Ctrl held, names are links.
void SourceEdit::updatePointer(Qt::KeyboardModifiers modifiers)
{
    const QPoint pos = viewport()->mapFromGlobal(QCursor::pos());
    const bool link = modifiers == Qt::ControlModifier && viewport()->rect().contains(pos) && !expressionAt(pos).isEmpty();
    viewport()->setCursor(link ? Qt::PointingHandCursor : Qt::IBeamCursor);
}

void SourceEdit::mouseMoveEvent(QMouseEvent *event)
{
    QPlainTextEdit::mouseMoveEvent(event);
    updatePointer(event->modifiers());
}

void SourceEdit::mouseReleaseEvent(QMouseEvent *event)
{
    QPlainTextEdit::mouseReleaseEvent(event);
    if (event->button() != Qt::LeftButton || event->modifiers() != Qt::ControlModifier || textCursor().hasSelection())
        return;
    const QPoint pos = event->position().toPoint();
    if (const QString expression = expressionAt(pos); !expression.isEmpty())
        emit definitionWanted(expression, cursorForPosition(pos).blockNumber() + 1);
}

void SourceEdit::keyPressEvent(QKeyEvent *event)
{
    QPlainTextEdit::keyPressEvent(event);
    updatePointer(event->key() == Qt::Key_Control ? event->modifiers() | Qt::ControlModifier : event->modifiers());
}

void SourceEdit::keyReleaseEvent(QKeyEvent *event)
{
    QPlainTextEdit::keyReleaseEvent(event);
    updatePointer(event->key() == Qt::Key_Control ? event->modifiers() & ~Qt::ControlModifier : event->modifiers());
}

void SourceEdit::showName(const QString &name)
{
    if (name.isEmpty())
        return;
    // For a function it can be the line where its body starts, some lines below the name.
    const QRegularExpression word(QStringLiteral("\\b%1\\b").arg(QRegularExpression::escape(name)));
    QTextBlock block = textCursor().block();
    auto m = word.match(block.text());
    for (int i = 0; i < 40 && !m.hasMatch() && block.previous().isValid(); i++) {
        block = block.previous();
        m = word.match(block.text());
    }
    if (!m.hasMatch())
        return;
    QTextCursor c(block);
    c.setPosition(block.position() + int(m.capturedStart()));
    c.setPosition(block.position() + int(m.capturedEnd()), QTextCursor::KeepAnchor);
    setTextCursor(c);
}

SourceView::SourceView(QWidget *parent) : QWidget(parent)
{
    m_files = new QComboBox;
    m_files->setEditable(true);
    m_files->setInsertPolicy(QComboBox::NoInsert);
    m_files->lineEdit()->setPlaceholderText(tr("Open a source file…"));
    m_files->completer()->setFilterMode(Qt::MatchContains);
    m_files->completer()->setCompletionMode(QCompleter::PopupCompletion);
    m_files->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_tabs = new QTabWidget;
    m_tabs->setDocumentMode(true);
    m_tabs->setTabsClosable(true);
    m_tabs->setMovable(true);
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_note->hide();
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    auto *paths = new QToolButton;
    paths->setText(tr("Paths…"));
    paths->setToolTip(tr("Say where source files are, if the program was built somewhere else"));
    connect(paths, &QToolButton::clicked, this, &SourceView::pathsRequested);
    m_find = new QPushButton(tr("Find the file…"));
    m_find->hide();
    connect(m_find, &QPushButton::clicked, this, [this] { emit findRequested(m_failed); });
    const auto travelButton = [this](const char *icon, QStyle::StandardPixmap fallback, const QString &text, void (SourceView::*f)()) {
        auto *b = new QToolButton;
        b->setIcon(QIcon::fromTheme(QLatin1String(icon), style()->standardIcon(fallback)));
        b->setToolTip(text);
        b->setAutoRaise(true);
        connect(b, &QToolButton::clicked, this, f);
        return b;
    };
    m_backButton = travelButton("go-previous", QStyle::SP_ArrowBack, tr("Back to where you were (Alt+Left)"), &SourceView::back);
    m_forwardButton = travelButton("go-next", QStyle::SP_ArrowForward, tr("Forward again (Alt+Right)"), &SourceView::forward);
    updateTravel();
    auto *top = new QHBoxLayout;
    top->addWidget(m_backButton);
    top->addWidget(m_forwardButton);
    top->addWidget(m_files, 1);
    top->addWidget(paths);
    auto *notes = new QHBoxLayout;
    notes->addWidget(m_note, 1);
    notes->addWidget(m_find);
    layout->addLayout(top);
    layout->addLayout(notes);
    layout->addWidget(m_tabs, 1);
    connect(m_files, &QComboBox::activated, this, [this](int i) {
        open(m_files->itemData(i).toString());
        m_files->setCurrentIndex(-1);
        m_files->clearEditText();
    });
    connect(m_tabs, &QTabWidget::tabCloseRequested, this, [this](int i) { delete m_tabs->widget(i); });
    connect(m_tabs, &QTabWidget::currentChanged, this, &SourceView::updateNote);
}

void SourceView::setSources(const QStringList &paths)
{
    m_files->clear();
    for (const QString &path : paths)
        m_files->addItem(QStringLiteral("%1  –  %2").arg(QFileInfo(path).fileName(), QFileInfo(path).path()), path);
    m_files->model()->sort(0);
    m_files->setCurrentIndex(-1);
}

bool SourceView::jump(const QString &path, int line, const QString &name)
{
    const auto *from = current();
    const Place place{from ? from->path() : QString(), from ? from->cursorLine() : 0};
    auto *edit = open(path, line);
    if (!edit)
        return false;
    edit->showName(name);
    edit->setFocus();
    if (from) {
        m_back << place;
        if (m_back.size() > 100)
            m_back.removeFirst();
        m_forward.clear();
    }
    updateTravel();
    return true;
}

void SourceView::travel(QList<Place> &from, QList<Place> &to)
{
    if (from.isEmpty())
        return;
    if (const auto *now = current())
        to << Place{now->path(), now->cursorLine()};
    const Place place = from.takeLast();
    if (auto *edit = open(place.path, place.line))
        edit->setFocus();
    updateTravel();
}

void SourceView::updateTravel()
{
    m_backButton->setEnabled(!m_back.isEmpty());
    m_forwardButton->setEnabled(!m_forward.isEmpty());
}

void SourceView::closeAll()
{
    m_back.clear();
    m_forward.clear();
    updateTravel();
    while (m_tabs->count())
        delete m_tabs->widget(0);
}

SourceEdit *SourceView::current() const { return qobject_cast<SourceEdit *>(m_tabs->currentWidget()); }

QList<SourceEdit *> SourceView::all() const
{
    QList<SourceEdit *> list;
    for (int i = 0; i < m_tabs->count(); i++)
        list << static_cast<SourceEdit *>(m_tabs->widget(i));
    return list;
}

SourceEdit *SourceView::find(const QString &path) const
{
    for (auto *e : all())
        if (e->path() == path)
            return e;
    return nullptr;
}

SourceEdit *SourceView::open(const QString &path, int line)
{
    SourceEdit *edit = find(path);
    if (!edit) {
        QFile file(path);
        if (path.isEmpty() || !file.open(QIODevice::ReadOnly) || file.size() > 20'000'000) {
            m_note->setText(tr("⚠ Cannot open %1").arg(path.isEmpty() ? tr("the source: it is not in the debug info") : path));
            m_note->show();
            m_failed = path;
            m_find->setVisible(!path.isEmpty());
            return nullptr;
        }
        edit = new SourceEdit(path);
        edit->setPlainText(QString::fromUtf8(file.readAll()));
        const int i = m_tabs->addTab(edit, QFileInfo(path).fileName());
        m_tabs->setTabToolTip(i, path);
        emit opened(edit);
    }
    m_tabs->setCurrentWidget(edit);
    updateNote();
    if (line > 0)
        edit->showLine(line);
    return edit;
}

void SourceView::updateNote()
{
    const auto *edit = current();
    const bool newer = edit && m_elfTime.isValid() && QFileInfo(edit->path()).lastModified() > m_elfTime;
    m_note->setText(tr("⚠ This file changed after the ELF was built, so lines may not match."));
    m_note->setVisible(newer);
    m_find->hide();
}

void SourceView::setCurrentPlace(const QString &path, int line, bool top)
{
    for (auto *e : all())
        if (e->path() != path)
            e->setCurrentLine(0, true);
    if (!path.isEmpty())
        if (auto *edit = open(path, line))
            edit->setCurrentLine(line, top);
}
