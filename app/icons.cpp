#include "app/icons.h"

#include <QGuiApplication>
#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>

namespace {

class Engine : public QIconEngine {
public:
    explicit Engine(Drawn what) : m_what(what) { }

    QIconEngine *clone() const override { return new Engine(*this); }
    bool isNull() override { return false; }
    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        QPixmap p(size);
        p.fill(Qt::transparent);
        QPainter painter(&p);
        paint(&painter, {{}, size}, mode, state);
        return p;
    }
    void paint(QPainter *p, const QRect &rect, QIcon::Mode mode, QIcon::State) override
    {
        const QPalette palette = QGuiApplication::palette();
        const QColor color = palette.color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active, mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::ButtonText);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        // On a grid of 16 by 16.
        const double side = std::min(rect.width(), rect.height());
        p->translate(rect.x() + (rect.width() - side) / 2, rect.y() + (rect.height() - side) / 2);
        p->scale(side / 18, side / 18); // with some room around it
        p->translate(1, 1);
        p->setPen(QPen(color, 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p->setBrush(Qt::NoBrush);
        draw(*p, color, mode == QIcon::Disabled);
        p->restore();
    }

private:
    static void lines(QPainter &p, std::initializer_list<QPointF> points) { p.drawPolyline(points.begin(), int(points.size())); }
    static void block(QPainter &p, const QColor &c, double x, double y, double w, double h) { p.fillRect(QRectF(x, y, w, h), c); }
    static void dot(QPainter &p, const QColor &c, double x, double y, double r)
    {
        p.save();
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(x, y), r, r);
        p.restore();
    }

    void draw(QPainter &p, const QColor &c, bool disabled) const
    {
        switch (m_what) {
        case Drawn::Spectrum:
            for (const auto &[x, h] : {std::pair(2.0, 4.0), {4.5, 11.0}, {7.0, 6.0}, {9.5, 8.5}, {12.0, 3.0}})
                block(p, c, x, 14 - h, 1.7, h);
            break;
        case Drawn::Tasks:
            for (const double y : {3.5, 8.0, 12.5}) {
                dot(p, c, 3, y, 1.2);
                lines(p, {{6, y}, {14, y}});
            }
            break;
        case Drawn::Source:
            lines(p, {{4.8, 4}, {1.3, 8}, {4.8, 12}});
            lines(p, {{11.2, 4}, {14.7, 8}, {11.2, 12}});
            lines(p, {{9.3, 2.7}, {6.7, 13.3}});
            break;
        case Drawn::Terminal:
            p.drawRoundedRect(QRectF(1.2, 2.5, 13.6, 11), 1.5, 1.5);
            lines(p, {{4, 6}, {6.3, 8}, {4, 10}});
            lines(p, {{8.2, 10.4}, {11.5, 10.4}});
            break;
        case Drawn::Profile:
            for (const auto &[y, w] : {std::pair(2.5, 12.0), {5.7, 8.0}, {8.9, 5.0}, {12.1, 2.5}})
                block(p, c, 2, y, w, 1.9);
            break;
        case Drawn::Events:
            for (const double y : {5.8, 10.2, 14.4})
                lines(p, {{1.5, y}, {14.5, y}});
            block(p, c, 2.5, 2.3, 3.5, 3);
            block(p, c, 7, 6.7, 2.5, 3);
            block(p, c, 10.5, 10.9, 3.5, 3);
            break;
        case Drawn::Chip:
            p.drawRoundedRect(QRectF(4, 4, 8, 8), 1, 1);
            for (const double at : {6.0, 10.0}) {
                lines(p, {{at, 1.5}, {at, 4}});
                lines(p, {{at, 12}, {at, 14.5}});
                lines(p, {{1.5, at}, {4, at}});
                lines(p, {{12, at}, {14.5, at}});
            }
            break;
        case Drawn::Breakpoint:
            dot(p, disabled ? c : QColor(0xD6, 0x3A, 0x3A), 8, 8, 5.2);
            break;
        case Drawn::Over: {
            QPainterPath path(QPointF(2, 9));
            path.cubicTo({3.5, 2.5}, {10.5, 2.5}, {13, 8});
            p.drawPath(path);
            lines(p, {{9.6, 7.6}, {13.1, 8.3}, {14, 4.8}});
            dot(p, c, 7.7, 12.3, 1.7);
            break;
        }
        case Drawn::Into:
            lines(p, {{8, 1.5}, {8, 9}});
            lines(p, {{4.8, 6}, {8, 9.2}, {11.2, 6}});
            dot(p, c, 8, 13, 1.7);
            break;
        case Drawn::Out:
            lines(p, {{8, 9.5}, {8, 2}});
            lines(p, {{4.8, 5}, {8, 1.8}, {11.2, 5}});
            dot(p, c, 8, 13, 1.7);
            break;
        case Drawn::Instruction:
            lines(p, {{2, 5}, {10, 5}});
            lines(p, {{7, 2}, {10.2, 5}, {7, 8}});
            lines(p, {{2, 13}, {14, 13}});
            block(p, c, 12.5, 2, 1.5, 6);
            break;
        case Drawn::Program:
            lines(p, {{8, 1.5}, {8, 9}});
            lines(p, {{4.8, 6}, {8, 9.2}, {11.2, 6}});
            lines(p, {{2, 10}, {2, 14}, {14, 14}, {14, 10}});
            break;
        case Drawn::Export:
            lines(p, {{8, 10}, {8, 2.2}});
            lines(p, {{4.8, 5.2}, {8, 2}, {11.2, 5.2}});
            lines(p, {{2, 10}, {2, 14}, {14, 14}, {14, 10}});
            break;
        case Drawn::Serve:
            p.drawRoundedRect(QRectF(1.3, 2, 5.5, 5), 1, 1);
            p.drawRoundedRect(QRectF(9.2, 9, 5.5, 5), 1, 1);
            lines(p, {{4, 7}, {4, 11.5}, {9.2, 11.5}});
            break;
        case Drawn::Snapshot:
            p.drawRoundedRect(QRectF(1.3, 4.5, 13.4, 9), 1.3, 1.3);
            lines(p, {{5, 4.5}, {6, 2.5}, {10, 2.5}, {11, 4.5}});
            p.drawEllipse(QPointF(8, 9), 2.5, 2.5);
            break;
        case Drawn::Markers:
            for (const double x : {2.5, 13.5})
                lines(p, {{x, 2}, {x, 14}});
            lines(p, {{6.8, 5.8}, {4.8, 8}, {6.8, 10.2}});
            lines(p, {{9.2, 5.8}, {11.2, 8}, {9.2, 10.2}});
            lines(p, {{4.8, 8}, {11.2, 8}});
            break;
        case Drawn::Statistics:
            lines(p, {{13, 5}, {13, 2.5}, {3, 2.5}, {8.5, 8}, {3, 13.5}, {13, 13.5}, {13, 11}});
            break;
        }
    }

    Drawn m_what;
};

} // namespace

QIcon drawnIcon(Drawn what) { return QIcon(new Engine(what)); }
