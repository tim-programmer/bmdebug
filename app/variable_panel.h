// A tree of variables with their values, which can be edited.
#pragma once
#include "probe/values.h"
#include "probe/variables.h"

#include <QColor>
#include <QWidget>
#include <vector>

class QLabel;
class QLineEdit;
class QTreeView;
class VariableFilter;
class VariableModel;

class VariablePanel : public QWidget {
    Q_OBJECT
public:
    // The watch list keeps its order and has no filter box.
    enum class Kind { All, Watch };
    explicit VariablePanel(Kind kind, QWidget *parent = nullptr);

    // `program` must outlive its use here.
    void setProgram(const probe::Program *program, std::vector<probe::Node> nodes);
    void setMarked(const std::vector<probe::Variable> &variables, const std::vector<QColor> &colors);
    void setTraced(const QStringList &paths) { m_traced = paths; }
    void setHexadecimal(const QStringList &paths);
    // Whether values can be read and written now. If not, the last ones are shown in grey.
    void setLive(bool live);

    // The words behind the values now in view.
    void addWords(std::vector<uint32_t> &words) const;
    void showValues(const probe::Snapshot &snapshot);

    VariableModel *model() const { return m_model; }
    QTreeView *tree() const { return m_tree; }
    QLineEdit *filter() const { return m_search; } // only for All

signals:
    void toggled(const probe::Variable &variable, bool on); // to be plotted
    void edited(const probe::Edit &edit);
    void message(const QString &text);
    void breakRequested(const QString &path); // stop when it changes
    void memoryRequested(const QString &path);
    void expressionRequested(const QString &path); // to be calculated with
    void traceRequested(const QString &path, bool on); // each write to be recorded
    void watchRequested(const QString &path, bool on);
    void hexadecimalRequested(const QString &path, bool on);

private:
    bool eventFilter(QObject *object, QEvent *event) override;
    std::vector<int> visible() const; // entries of the model
    void filterChanged(const QString &text);
    void firstMatch(bool plot);
    void showMenu(const QPoint &pos);

    Kind m_kind;
    QStringList m_traced;
    VariableModel *m_model;
    VariableFilter *m_filter;
    QLineEdit *m_search = nullptr;
    QLabel *m_noMatch = nullptr;
    QTreeView *m_tree;
};
