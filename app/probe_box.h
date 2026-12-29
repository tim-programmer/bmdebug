// Chooses which of the plugged in debug probes to use. Looks for them whenever its list opens.
#pragma once
#include "probe/connection.h"

#include <QComboBox>
#include <QMap>

class ProbeBox : public QComboBox {
    Q_OBJECT

public:
    explicit ProbeBox(QWidget *parent = nullptr); // reads what was chosen before

    // Each kind of probe has its own choice.
    void setKind(probe::Endpoint::Kind kind);
    std::string id() const; // for Endpoint::serial
    QString name() const { return m_chosen.value(int(m_kind)).text; }
    void choose(const QString &id, const QString &name); // it need not be plugged in
    void refresh();
    void showPopup() override;

private:
    void remember(const QString &id, const QString &name);
    void fill(const std::vector<probe::ProbeInfo> &probes, bool looked);
    QString key() const { return QStringLiteral("probe%1").arg(int(m_kind)); }

    probe::Endpoint::Kind m_kind = probe::Endpoint::Kind::CmsisDap;
    struct Choice { QString id, text; };
    QMap<int, Choice> m_chosen; // by kind; an empty id takes the only one
};
