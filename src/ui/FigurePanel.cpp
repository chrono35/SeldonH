/* ---------------------------------------------------------------------

Copyright © CNRS	2026

Authors :
	Philippe DUFRESNE

This software is a computer program whose purpose is to help
archaeologists and geologists date samples, compute events, build
ChronoModel models and interpret their results, with a local or
remote language model.

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <https://www.gnu.org/licenses/>.

SPDX-License-Identifier: GPL-3.0-or-later
--------------------------------------------------------------------- */

#include "FigurePanel.h"

#include <QApplication>
#include <QFileDialog>
#include <QBuffer>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHash>
#include <QSvgGenerator>
#include <QSvgRenderer>
#include <QJsonObject>

#include "ChrScene.h"
#include <QHBoxLayout>
#include <QJsonArray>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPair>
#include <QPushButton>
#include <QTabWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <vector>

#include "../methods/common/Density.h"

namespace seldon {

// ---------------------------------------------------------------- CurveSpec

bool CurveSpec::fromJson(const QJsonObject& o, CurveSpec& out, QString* err)
{
    out = CurveSpec();
    out.title  = o.value("title").toString();
    out.xlabel = o.value("xlabel").toString();
    out.ylabel = o.value("ylabel").toString();
    out.fill   = o.value("fill").toBool(false);
    if (o.contains("hpd")) {
        const QJsonValue hv = o.value("hpd");
        if (hv.isBool()) out.hpdLevel = hv.toBool() ? 95.0 : 0.0;
        else out.hpdLevel = std::clamp(hv.toDouble(95.0), 0.0, 100.0);
    }

    out.xReverse = o.value("xreverse").toBool(false);
    out.yReverse = o.value("yreverse").toBool(false);
    out.yFromZero = o.value("yzero").toBool(true);
    out.showYAxis = o.contains("yaxis") ? o.value("yaxis").toBool(true) : !out.fill;
    const QString layout = o.value("layout").toString().trimmed().toLower();
    out.rows = layout == "rows" || (layout.isEmpty() && out.fill);

    auto toVec = [](const QJsonValue& v) {
        QVector<double> r;
        for (const QJsonValue& x : v.toArray()) r.append(x.toDouble(std::nan("")));
        return r;
    };
    const QVector<double> sharedX = toVec(o.value("x"));
    for (const QJsonValue& sv : o.value("series").toArray()) {
        const QJsonObject s = sv.toObject();
        CurveSeries cs;
        cs.name = s.value("name").toString();
        if (s.contains("color")) {
            const QColor col(s.value("color").toString());
            if (col.isValid()) cs.color = col;
        }
        cs.fill = s.value("fill").toBool(true);
        cs.width = std::clamp(s.value("width").toDouble(1.8), 0.3, 6.0);
        cs.points = s.value("points").toBool(false);
        cs.dash = s.value("dash").toBool(false);
        cs.y = toVec(s.value("y"));
        if (s.contains("y2")) {
            cs.y2 = toVec(s.value("y2"));
            if (s.contains("x2")) cs.x2 = toVec(s.value("x2"));
            cs.alpha = std::clamp(s.value("alpha").toDouble(0.25), 0.02, 1.0);
            cs.bandLine = s.contains("width");
        }
        cs.x = s.contains("x") ? toVec(s.value("x")) : sharedX;
        if (cs.x.isEmpty() && !cs.y.isEmpty()) {            // sans x : indices
            for (int i = 0; i < cs.y.size(); ++i) cs.x.append(i);
        }
        cs.bars = s.value("bars").toBool(false);
        cs.barWidth = s.value("barwidth").toDouble(0.0);
        cs.markers = s.value("markers").toBool(false);
        // Barres d'erreur : liste (une par point) ou nombre (le même pour tous).
        auto errVec = [&](const char* key) {
            QVector<double> e;
            const QJsonValue v = s.value(QLatin1String(key));
            if (v.isArray()) e = toVec(v);
            else if (v.isDouble()) e = QVector<double>(cs.y.size(), v.toDouble());
            if (e.size() != cs.y.size()) e.clear();
            for (double& d : e) d = std::isnan(d) ? 0.0 : std::abs(d);
            return e;
        };
        cs.xerr = errVec("xerr");
        cs.yerr = errVec("yerr");
        if (cs.bars && !(cs.barWidth > 0)) {                // largeur par défaut : écart minimal entre deux x
            double w = 1e300;
            for (int i = 1; i < cs.x.size(); ++i) if (std::abs(cs.x[i] - cs.x[i - 1]) > 0) w = std::min(w, std::abs(cs.x[i] - cs.x[i - 1]));
            cs.barWidth = w < 1e300 ? w : 1.0;
        }
        if (!cs.x2.isEmpty() && cs.x2.size() != cs.y2.size()) cs.x2.clear();
        if (!cs.y2.isEmpty() && cs.y2.size() != cs.y.size()) {
            if (err) *err = QObject::tr("Série « %1 » : y2 doit avoir la même longueur que y.").arg(cs.name);
            return false;
        }
        // Un seul point suffit pour des barres, des points ou des marqueurs ; deux pour une courbe.
        const int minPts = (cs.bars || cs.points || cs.markers) ? 1 : 2;
        if (cs.x.size() != cs.y.size() || cs.y.size() < minPts) {
            if (err) *err = QObject::tr("Série « %1 » : x et y doivent avoir la même longueur (≥ 2).").arg(cs.name);
            return false;
        }
        out.series.append(cs);
    }
    for (const QJsonValue& bv : o.value("boxes").toArray()) {
        const QJsonObject b = bv.toObject();
        BoxStat bs;
        bs.name = b.value("name").toString();
        bs.q1 = b.value("q1").toDouble(std::nan(""));
        bs.median = b.value("median").toDouble(std::nan(""));
        bs.q3 = b.value("q3").toDouble(std::nan(""));
        bs.low = b.value("low").toDouble(bs.q1);
        bs.high = b.value("high").toDouble(bs.q3);
        bs.outliers = toVec(b.value("outliers"));
        if (std::isnan(bs.q1) || std::isnan(bs.median) || std::isnan(bs.q3)) {
            if (err) *err = QObject::tr("Boîte « %1 » : q1, median et q3 sont nécessaires.").arg(bs.name);
            return false;
        }
        out.boxes.append(bs);
    }
    if (!out.boxes.isEmpty()) {                             // échelle ajustée aux données, axe vertical toujours affiché
        out.yFromZero = o.value("yzero").toBool(false);
        out.showYAxis = true;
        out.rows = false;
    }
    if (out.series.isEmpty() && out.boxes.isEmpty()) {
        if (err) *err = QObject::tr("Aucune série à tracer.");
        return false;
    }
    return true;
}

// -------------------------------------------------------------- CurveWidget

namespace {

double niceStep(double range, int target)
{
    const double raw = range / std::max(1, target);
    const double mag = std::pow(10.0, std::floor(std::log10(raw)));
    const double f = raw / mag;
    const double nice = f < 1.5 ? 1 : f < 3.5 ? 2 : f < 7.5 ? 5 : 10;
    return nice * mag;
}

// Couleurs de ChronoModel (Painting::mainColorDark / mainColorLight, vue de calibration : trait foncé, remplissage clair
// avec une opacité de 100/255). Les séries suivantes utilisent cette palette.
const QColor kCmPen(31, 80, 128);
const QColor kCmBrush(49, 112, 176);
const QColor kPalette[] = { kCmPen, QColor("#e1572a"), QColor("#2aa876"),
                            QColor("#a52ae1"), QColor("#d9a400"), QColor("#2ac3d9") };

// Trait et remplissage de la série d'indice i. En lignes, la couleur par défaut est celle de ChronoModel pour toutes.
void seriesColors(const CurveSeries& s, int i, QColor& pen, QColor& brush, bool rows = false)
{
    if (s.color.isValid())  { pen = s.color; brush = s.color; }
    else if (i == 0 || rows) { pen = kCmPen;  brush = kCmBrush; }
    else                    { pen = kPalette[i % 6]; brush = pen; }
    brush.setAlpha(100);
}


// Valeur interpolée linéairement d'une série (x croissant ou non) en xv.
double valueAt(const CurveSeries& s, double xv)
{
    for (int i = 1; i < s.x.size(); ++i) {
        const double a = s.x[i - 1], b = s.x[i];
        if (std::isnan(a) || std::isnan(b) || std::isnan(s.y[i - 1]) || std::isnan(s.y[i])) continue;
        if ((xv >= a && xv <= b) || (xv >= b && xv <= a))
            return b == a ? s.y[i] : s.y[i - 1] + (s.y[i] - s.y[i - 1]) * (xv - a) / (b - a);
    }
    return 0.0;
}

// Régions HPD (niveau en %) d'une série considérée comme une densité. Vide si le niveau est 0 ou si la série
// n'est pas une densité (valeurs négatives, aire nulle).
QVector<QPair<double, double>> hpdRegions(const CurveSeries& s, double level)
{
    QVector<QPair<double, double>> out;
    if (!(level > 0.0) || level >= 100.0) return out;
    std::vector<std::pair<double, double>> pts;
    for (int i = 0; i < s.x.size(); ++i) {
        if (std::isnan(s.x[i]) || std::isnan(s.y[i])) continue;
        if (s.y[i] < 0.0) return out;
        pts.emplace_back(s.x[i], s.y[i]);
    }
    if (pts.size() < 3) return out;
    std::sort(pts.begin(), pts.end());
    seldon::Density d;
    for (const auto& pt : pts) { d.t.push_back(pt.first); d.v.push_back(pt.second); }
    if (!(seldon::densityArea(d) > 0.0)) return out;
    for (const seldon::Interval& iv : seldon::hpdIntervals(d, level)) out.append({ iv.from, iv.to });
    return out;
}

} // namespace

CurveWidget::CurveWidget(const CurveSpec& spec, QWidget* parent) : QWidget(parent)
{
    setSpec(spec);
}

void CurveWidget::setSpec(const CurveSpec& spec)
{
    spec_ = spec;
    setMinimumSize(280, spec_.stacked() ? std::max(200, 80 + 30 * int(spec_.series.size())) : 200);
    update();
}

QSize CurveWidget::exportSize(const QSize& base) const
{
    if (!spec_.stacked()) return base;
    const double k = base.width() / 800.0;
    return QSize(base.width(), std::max(base.height(), int(std::lround(k * (90 + 70 * spec_.series.size())))));
}

void CurveWidget::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    paintTo(p, rect());
}

QImage CurveWidget::renderHiDpi(const QSize& logical, qreal dpr) const
{
    const qreal k = std::max<qreal>(1.0, dpr);
    QImage img(QSize(int(std::ceil(logical.width() * k)), int(std::ceil(logical.height() * k))), QImage::Format_ARGB32);
    img.setDevicePixelRatio(k);
    img.fill(Qt::white);
    QPainter p(&img);
    paintTo(p, QRect(QPoint(0, 0), logical));
    return img;
}

QImage CurveWidget::render(const QSize& size) const
{
    QImage img(size, QImage::Format_ARGB32);
    img.fill(Qt::white);
    QPainter p(&img);
    paintTo(p, QRect(QPoint(0, 0), size));
    return img;
}

QByteArray CurveWidget::renderSvg(const QSize& size, const QString& title) const
{
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    QSvgGenerator gen;
    gen.setOutputDevice(&buf);
    gen.setSize(size);
    gen.setViewBox(QRect(QPoint(0, 0), size));
    gen.setResolution(96);                       // tailles de police cohérentes avec l'écran
    gen.setTitle(title.isEmpty() ? spec_.title : title);
    gen.setDescription(QStringLiteral("SeldonH"));
    QPainter p(&gen);
    paintTo(p, QRect(QPoint(0, 0), size));       // p.device() != this : rendu « export » (fond blanc, texte noir)
    p.end();
    return out;
}

void CurveWidget::paintTo(QPainter& p, const QRect& r) const
{
    p.setRenderHint(QPainter::Antialiasing, true);
    const bool exporting = p.device() != this;
    const QColor bg  = exporting ? Qt::white : palette().color(QPalette::Base);
    const QColor fg  = exporting ? Qt::black : palette().color(QPalette::Text);
    QColor grid = fg; grid.setAlphaF(0.12);
    p.fillRect(r, bg);

    // Bornes des données
    double xmin = 1e300, xmax = -1e300, ymin = spec_.yFromZero ? 0.0 : 1e300, ymax = -1e300;
    for (const CurveSeries& s : spec_.series)
        for (int i = 0; i < s.x.size(); ++i) {
            if (std::isnan(s.x[i]) || std::isnan(s.y[i])) continue;
            const double ex = i < s.xerr.size() ? s.xerr[i] : 0.0, ey = i < s.yerr.size() ? s.yerr[i] : 0.0;
            const double hw = s.bars ? s.barWidth / 2 : 0.0;
            xmin = std::min(xmin, s.x[i] - ex - hw); xmax = std::max(xmax, s.x[i] + ex + hw);
            ymin = std::min(ymin, s.y[i] - ey); ymax = std::max(ymax, s.y[i] + ey);
            if (s.bars) ymin = std::min(ymin, 0.0);
            if (i < s.y2.size() && !std::isnan(s.y2[i])) { ymin = std::min(ymin, s.y2[i]); ymax = std::max(ymax, s.y2[i]); }
            if (i < s.x2.size() && !std::isnan(s.x2[i])) { xmin = std::min(xmin, s.x2[i]); xmax = std::max(xmax, s.x2[i]); }
        }
    const bool boxed = !spec_.boxes.isEmpty();
    if (boxed) {                                        // boîtes en 1, 2, … n sur un axe à catégories
        xmin = 0.5;
        xmax = spec_.boxes.size() + 0.5;
        for (const BoxStat& b : spec_.boxes) {
            ymin = std::min({ ymin, b.low, b.q1 });
            ymax = std::max({ ymax, b.high, b.q3 });
            for (double o : b.outliers) if (!std::isnan(o)) { ymin = std::min(ymin, o); ymax = std::max(ymax, o); }
        }
    }
    if (!(xmax > xmin)) { xmin -= 0.5; xmax = xmin + 1; }
    if (!(ymax > ymin)) { ymin -= 0.5; ymax = ymin + 1; }
    if (!spec_.yFromZero) ymin -= 0.05 * (ymax - ymin);
    ymax += 0.05 * (ymax - ymin);
    // Points ou barres : un peu de marge sur les côtés, pour ne pas couper les marqueurs au bord du cadre.
    if (!boxed) {
        bool discrete = false;
        for (const CurveSeries& s : spec_.series) discrete = discrete || s.points || s.markers || !s.xerr.isEmpty();
        if (discrete) { const double m = 0.04 * (xmax - xmin); xmin -= m; xmax += m; }
    }

    const bool stacked = spec_.stacked();
    const bool showY = spec_.showYAxis && !stacked;            // en lignes : une échelle par ligne, pas d'axe commun
    // Légende sous le titre, hors de la zone des courbes (05/11/2026 : elle gênait la lecture), en petits caractères, sur une
    // ou plusieurs lignes : chaque série nommée = symbole + nom, à la suite. Pas de légende en lignes (nom sur chaque ligne).
    QFont legendFont = p.font();
    legendFont.setPointSizeF(std::max(6.0, p.font().pointSizeF() * 0.82));
    const QFontMetrics lfm(legendFont);
    struct LegendItem { int series; QString text; int width; QRect box; };
    QVector<LegendItem> legend;
    int legendH = 0;
    if (!stacked) {
        const int avail = std::max(80, r.width() - 52);
        const int rowH = lfm.height() + 3;
        int x = 0, rows = 0;
        for (int k = 0; k < spec_.series.size(); ++k) {
            const QString& n = spec_.series[k].name;
            if (n.isEmpty()) continue;
            const QString t = lfm.elidedText(n, Qt::ElideRight, avail - 26);
            const int w = 22 + lfm.horizontalAdvance(t) + 14;
            if (rows == 0) rows = 1;
            if (x > 0 && x + w > avail) { x = 0; ++rows; }
            legend.append({ k, t, w, QRect(x, (rows - 1) * rowH, w, rowH) });
            x += w;
        }
        legendH = rows * rowH + (rows ? 4 : 0);
    }
    const int left = showY ? 56 : 26, right = 26, top = (spec_.title.isEmpty() ? 14 : 34) + legendH, bottom = 46;
    const QRect pr(r.left() + left, r.top() + top, r.width() - left - right, r.height() - top - bottom);
    if (pr.width() < 20 || pr.height() < 20) return;

    auto X = [&](double x) {
        const double t = (x - xmin) / (xmax - xmin);
        return pr.left() + (spec_.xReverse ? 1.0 - t : t) * pr.width();
    };
    auto Y = [&](double y) {
        const double t = (y - ymin) / (ymax - ymin);
        return pr.bottom() - (spec_.yReverse ? 1.0 - t : t) * pr.height();
    };

    QFont f = p.font();
    p.setPen(fg);
    if (!spec_.title.isEmpty()) {
        QFont tf = f; tf.setBold(true); tf.setPointSizeF(f.pointSizeF() + 1);
        p.setFont(tf);
        p.drawText(QRect(r.left(), r.top() + 4, r.width(), 24), Qt::AlignCenter, spec_.title);
        p.setFont(f);
    }

    // Grille et graduations
    const double sx = niceStep(xmax - xmin, std::max(2, pr.width() / 80));
    const double sy = niceStep(ymax - ymin, std::max(2, pr.height() / 50));
    if (boxed) {                                        // axe à catégories : nom de chaque boîte
        const double slot = double(pr.width()) / spec_.boxes.size();
        for (int k = 0; k < spec_.boxes.size(); ++k)
            p.drawText(QRectF(X(k + 1) - slot / 2, pr.bottom() + 4, slot, 16), Qt::AlignCenter,
                       p.fontMetrics().elidedText(spec_.boxes[k].name, Qt::ElideRight, int(slot) - 4));
    } else
    for (double x = std::ceil(xmin / sx) * sx; x <= xmax + 1e-9; x += sx) {
        p.setPen(grid); p.drawLine(QPointF(X(x), pr.top()), QPointF(X(x), pr.bottom()));
        p.setPen(fg);
        p.drawText(QRectF(X(x) - 30, pr.bottom() + 4, 60, 16), Qt::AlignCenter, QString::number(std::abs(x) < 1e-9 * sx ? 0.0 : x, 'g', 6));
    }
    for (double y = std::ceil(ymin / sy) * sy; showY && y <= ymax + 1e-9; y += sy) {
        p.setPen(grid); p.drawLine(QPointF(pr.left(), Y(y)), QPointF(pr.right(), Y(y)));
        p.setPen(fg);
        p.drawText(QRectF(r.left() + 2, Y(y) - 8, left - 8, 16), Qt::AlignRight | Qt::AlignVCenter,
                   QString::number(std::abs(y) < 1e-9 * sy ? 0.0 : y, 'g', 4));      // pas de « 4e-20 » à la place de 0
    }
    p.setPen(fg);
    p.drawRect(pr);
    if (!spec_.xlabel.isEmpty())
        p.drawText(QRect(pr.left(), r.bottom() - 20, pr.width(), 18), Qt::AlignCenter, spec_.xlabel);
    if (showY && !spec_.ylabel.isEmpty()) {
        p.save();
        p.translate(r.left() + 12, pr.center().y());
        p.rotate(-90);
        p.drawText(QRect(-pr.height() / 2, -10, pr.height(), 20), Qt::AlignCenter, spec_.ylabel);
        p.restore();
    }

    // Une courbe (trait + remplissage HPD), avec l'échelle verticale `Yf`.
    auto drawSeries = [&](const CurveSeries& s, int ci, const std::function<double(double)>& Yf) {
        QColor c, bc;
        seriesColors(s, ci, c, bc, stacked);
        if (!s.y2.isEmpty()) {                             // bande entre y et y2
            QPainterPath band;
            bool first = true;
            for (int i = 0; i < s.x.size(); ++i) {
                if (std::isnan(s.x[i]) || std::isnan(s.y[i])) continue;
                const QPointF pt(X(s.x[i]), Yf(s.y[i]));
                if (first) { band.moveTo(pt); first = false; } else band.lineTo(pt);
            }
            for (int i = s.x.size() - 1; i >= 0; --i) {
                const double xb = s.x2.isEmpty() ? s.x[i] : s.x2[i];
                if (!std::isnan(xb) && !std::isnan(s.y2[i])) band.lineTo(QPointF(X(xb), Yf(s.y2[i])));
            }
            band.closeSubpath();
            QColor fc = c;
            fc.setAlphaF(s.alpha);
            p.fillPath(band, fc);
            if (s.bandLine) {
                p.setPen(QPen(c, s.width, s.dash ? Qt::DashLine : Qt::SolidLine));
                p.setBrush(Qt::NoBrush);
                p.drawPath(band);
            }
            return;
        }
        // Barres d'erreur (± xerr, ± yerr), avec un petit trait à chaque bout ; dessinées sous les points.
        auto errorBars = [&]() {
            if (s.xerr.isEmpty() && s.yerr.isEmpty()) return;
            QColor ec = c;
            ec.setAlphaF(0.8);
            p.setPen(QPen(ec, 1.0));
            const double cap = 3.0;
            for (int i = 0; i < s.x.size(); ++i) {
                if (std::isnan(s.x[i]) || std::isnan(s.y[i])) continue;
                const double px = X(s.x[i]), py = Yf(s.y[i]);
                if (i < s.yerr.size() && s.yerr[i] > 0) {
                    const double y1 = Yf(s.y[i] - s.yerr[i]), y2 = Yf(s.y[i] + s.yerr[i]);
                    p.drawLine(QPointF(px, y1), QPointF(px, y2));
                    p.drawLine(QPointF(px - cap, y1), QPointF(px + cap, y1));
                    p.drawLine(QPointF(px - cap, y2), QPointF(px + cap, y2));
                }
                if (i < s.xerr.size() && s.xerr[i] > 0) {
                    const double x1 = X(s.x[i] - s.xerr[i]), x2 = X(s.x[i] + s.xerr[i]);
                    p.drawLine(QPointF(x1, py), QPointF(x2, py));
                    p.drawLine(QPointF(x1, py - cap), QPointF(x1, py + cap));
                    p.drawLine(QPointF(x2, py - cap), QPointF(x2, py + cap));
                }
            }
        };
        if (s.bars) {                                      // histogramme : barres de 0 à y, bord plus foncé
            QColor fc = c;
            fc.setAlphaF(0.55);
            p.setPen(QPen(c.darker(130), 0.8));
            p.setBrush(fc);
            for (int i = 0; i < s.x.size(); ++i) {
                if (std::isnan(s.x[i]) || std::isnan(s.y[i]) || s.y[i] == 0.0) continue;     // classe vide : rien
                const double x1 = X(s.x[i] - s.barWidth / 2), x2 = X(s.x[i] + s.barWidth / 2);
                p.drawRect(QRectF(QPointF(std::min(x1, x2), std::min(Yf(0), Yf(s.y[i]))),
                                  QPointF(std::max(x1, x2), std::max(Yf(0), Yf(s.y[i])))));
            }
            p.setBrush(Qt::NoBrush);
            errorBars();
            return;
        }
        if (s.points || s.markers) errorBars();
        if (s.markers) {                                   // courbe de mesures : trait fin puis points pleins
            QPainterPath line;
            bool started = false;
            for (int i = 0; i < s.x.size(); ++i) {
                if (std::isnan(s.x[i]) || std::isnan(s.y[i])) { started = false; continue; }
                const QPointF pt(X(s.x[i]), Yf(s.y[i]));
                if (!started) { line.moveTo(pt); started = true; } else line.lineTo(pt);
            }
            p.setPen(QPen(c, std::min(s.width, 1.4), s.dash ? Qt::DashLine : Qt::SolidLine));
            p.setBrush(Qt::NoBrush);
            p.drawPath(line);
            p.setPen(QPen(c.darker(120), 0.8));
            p.setBrush(c);
            for (int i = 0; i < s.x.size(); ++i)
                if (!std::isnan(s.x[i]) && !std::isnan(s.y[i])) p.drawEllipse(QPointF(X(s.x[i]), Yf(s.y[i])), 3.0, 3.0);
            p.setBrush(Qt::NoBrush);
            return;
        }
        if (s.points) {                                    // nuage de points : petits disques semi-transparents
            QColor dc = c;
            dc.setAlphaF(s.x.size() > 800 ? 0.35 : 0.7);
            p.setPen(Qt::NoPen);
            p.setBrush(dc);
            const double rad = s.x.size() > 800 ? 1.6 : 2.4;
            for (int i = 0; i < s.x.size(); ++i)
                if (!std::isnan(s.x[i]) && !std::isnan(s.y[i])) p.drawEllipse(QPointF(X(s.x[i]), Yf(s.y[i])), rad, rad);
            p.setBrush(Qt::NoBrush);
            return;
        }
        QPainterPath path;
        bool started = false;
        for (int i = 0; i < s.x.size(); ++i) {
            if (std::isnan(s.x[i]) || std::isnan(s.y[i])) { started = false; continue; }
            const QPointF pt(X(s.x[i]), Yf(s.y[i]));
            if (!started) { path.moveTo(pt); started = true; } else path.lineTo(pt);
        }
        if (spec_.fill && s.fill) {
            const QColor fc = bc;
            const auto intervals = hpdRegions(s, spec_.hpdLevel);
            std::vector<int> order(s.x.size());
            for (int i = 0; i < int(order.size()); ++i) order[i] = i;
            std::sort(order.begin(), order.end(), [&](int a, int b) { return s.x[a] < s.x[b]; });
            if (intervals.isEmpty()) {                     // pas de HPD (niveau 0 ou série non positive) : toute l'aire
                QPainterPath area = path;
                area.lineTo(X(s.x.last()), Yf(0));
                area.lineTo(X(s.x.first()), Yf(0));
                area.closeSubpath();
                p.fillPath(area, fc);
            } else {
                for (const auto& iv : intervals) {
                    QPainterPath area;
                    area.moveTo(X(iv.first), Yf(0));
                    area.lineTo(X(iv.first), Yf(valueAt(s, iv.first)));
                    for (int i : order)       // par x croissant, même si la série est en ordre décroissant (axe d'âges)
                        if (s.x[i] > iv.first && s.x[i] < iv.second && !std::isnan(s.y[i])) area.lineTo(X(s.x[i]), Yf(s.y[i]));
                    area.lineTo(X(iv.second), Yf(valueAt(s, iv.second)));
                    area.lineTo(X(iv.second), Yf(0));
                    area.closeSubpath();
                    p.fillPath(area, fc);
                }
            }
        }
        p.setPen(QPen(c, s.width, s.dash ? Qt::DashLine : Qt::SolidLine));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
    };

    if (stacked) {
        // Une série par ligne : axe horizontal commun, chaque densité mise à l'échelle de sa ligne, nom en haut à gauche.
        const int n = int(spec_.series.size());
        const double rowH = double(pr.height()) / n;
        for (int k = 0; k < n; ++k) {
            const CurveSeries& s = spec_.series[k];
            const QRectF band(pr.left(), pr.top() + k * rowH, pr.width(), rowH);
            double smax = 0.0;
            for (double v : s.y) if (!std::isnan(v)) smax = std::max(smax, v);
            if (!(smax > 0)) smax = 1.0;
            const double head = std::min(16.0, band.height() * 0.3);       // place du nom au-dessus de la courbe
            auto Yk = [&](double y) { return band.bottom() - y / smax * (band.height() - head - 2); };
            p.save();
            p.setClipRect(band.adjusted(0, 0, 0, 1));
            drawSeries(s, k, Yk);
            p.restore();
            if (k > 0) {
                p.setPen(QPen(fg, 0.6));
                p.drawLine(QPointF(pr.left(), band.top()), QPointF(pr.right(), band.top()));
            }
            if (!s.name.isEmpty()) {
                p.setPen(fg);
                p.drawText(QRectF(band.left() + 6, band.top() + 1, band.width() - 12, head + 1), Qt::AlignLeft | Qt::AlignVCenter,
                           p.fontMetrics().elidedText(s.name, Qt::ElideRight, int(band.width()) - 12));
            }
        }
        return;
    }

    // Courbes superposées
    p.setClipRect(pr.adjusted(-1, -1, 1, 1));
    int ci = 0;
    for (const CurveSeries& s : spec_.series) drawSeries(s, ci++, Y);
    if (boxed) {                                        // boîtes à moustaches
        const double slot = double(pr.width()) / spec_.boxes.size();
        const double hw = std::min(40.0, slot * 0.3);
        for (int k = 0; k < spec_.boxes.size(); ++k) {
            const BoxStat& b = spec_.boxes[k];
            CurveSeries dummy;
            QColor c, bc;
            seriesColors(dummy, k, c, bc, false);
            const double cx = X(k + 1);
            QColor fc = c;
            fc.setAlphaF(0.35);
            p.setPen(QPen(c.darker(120), 1.2));
            p.drawLine(QPointF(cx, Y(b.low)), QPointF(cx, Y(b.q1)));       // moustaches
            p.drawLine(QPointF(cx, Y(b.q3)), QPointF(cx, Y(b.high)));
            p.drawLine(QPointF(cx - hw / 2, Y(b.low)), QPointF(cx + hw / 2, Y(b.low)));
            p.drawLine(QPointF(cx - hw / 2, Y(b.high)), QPointF(cx + hw / 2, Y(b.high)));
            p.setBrush(fc);
            p.drawRect(QRectF(QPointF(cx - hw, Y(b.q3)), QPointF(cx + hw, Y(b.q1))));
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(c.darker(150), 2.2));
            p.drawLine(QPointF(cx - hw, Y(b.median)), QPointF(cx + hw, Y(b.median)));
            p.setPen(QPen(c.darker(120), 1.0));
            for (double o : b.outliers) if (!std::isnan(o)) p.drawEllipse(QPointF(cx, Y(o)), 3.0, 3.0);
        }
    }
    p.setClipping(false);

    // Légende : sous le titre, centrée ligne par ligne
    if (!legend.isEmpty()) {
        p.save();
        p.setFont(legendFont);
        const int y0 = r.top() + (spec_.title.isEmpty() ? 6 : 30);
        QHash<int, int> rowWidth;
        for (const LegendItem& it : legend) rowWidth[it.box.y()] = std::max(rowWidth.value(it.box.y()), it.box.right() + 1);
        for (const LegendItem& it : legend) {
            const CurveSeries& s = spec_.series[it.series];
            QColor c, bc;
            seriesColors(s, it.series, c, bc);
            const int xr = r.left() + (r.width() - rowWidth.value(it.box.y())) / 2 + it.box.x();
            const int yc = y0 + it.box.y() + it.box.height() / 2;
            if (s.points || s.markers) {
                if (s.markers) { p.setPen(QPen(c, 1.2)); p.drawLine(xr, yc, xr + 18, yc); }
                p.setPen(Qt::NoPen);
                p.setBrush(c);
                p.drawEllipse(QPointF(xr + 9, yc), 2.5, 2.5);
                p.setBrush(Qt::NoBrush);
            } else if (!s.y2.isEmpty() || s.bars) {
                QColor fc = c;
                fc.setAlphaF(std::max(0.35, s.alpha));
                p.fillRect(QRectF(xr, yc - 4, 18, 8), fc);
            } else {
                p.setPen(QPen(c, 2, s.dash ? Qt::DashLine : Qt::SolidLine));
                p.drawLine(xr, yc, xr + 18, yc);
            }
            p.setPen(fg);
            p.drawText(QRect(xr + 22, y0 + it.box.y(), it.width - 22, it.box.height()), Qt::AlignLeft | Qt::AlignVCenter, it.text);
        }
        p.restore();
    }
}

// -------------------------------------------------------------- FigurePanel

FigurePanel::FigurePanel(QWidget* parent) : QWidget(parent)
{
    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);

    auto* bar = new QHBoxLayout;
    auto* title = new QLabel(tr("<b>Graphiques</b>"));
    auto* saveBtn = new QPushButton(tr("Enregistrer…"));
    bar->addWidget(title);
    bar->addStretch();
    bar->addWidget(saveBtn);
    lay->addLayout(bar);

    tabs_ = new QTabWidget;
    tabs_->setTabsClosable(true);
    tabs_->setDocumentMode(true);
    lay->addWidget(tabs_, 1);

    placeholder_ = new QLabel(tr("Aucune figure pour l'instant.\n\nIci s'ouvrent les graphiques calculés par SeldonH : densités calibrées et régions HPD, "
                                 "Events, durées, nuages de points de corrélation, scènes d'un modèle .chr, et l'aide (F1).\n\n"
                                 "Un clic sur une vignette de la conversation la rouvre ici ; « Enregistrer… » l'exporte en PNG ou SVG."));
    static_cast<QLabel*>(placeholder_)->setAlignment(Qt::AlignCenter);
    static_cast<QLabel*>(placeholder_)->setWordWrap(true);
    lay->addWidget(placeholder_, 1);

    connect(tabs_, &QTabWidget::tabCloseRequested, this, [this](int i) {
        QWidget* w = tabs_->widget(i);
        tabs_->removeTab(i);
        delete w;
        updatePlaceholder();
    });
    connect(saveBtn, &QPushButton::clicked, this, &FigurePanel::saveCurrent);
    updatePlaceholder();
}

// ---------------------------------------------------------------- figure externe (image SVG ou PNG)

ImageFigure::ImageFigure(const QByteArray& data, bool svg, QWidget* parent) : QWidget(parent), data_(data), svg_(svg)
{
    if (!svg_) raster_.loadFromData(data_);
    setMinimumSize(200, 150);
}

bool ImageFigure::isValid() const
{
    if (svg_) return QSvgRenderer(data_).isValid();
    return !raster_.isNull();
}

QSize ImageFigure::naturalSize() const
{
    if (svg_) {
        const QSize s = QSvgRenderer(data_).defaultSize();
        return s.isValid() ? s : QSize(800, 600);
    }
    return raster_.size();
}

void ImageFigure::paintTo(QPainter& p, const QRect& r) const
{
    p.fillRect(r, Qt::white);
    const QSize nat = naturalSize();
    if (nat.isEmpty()) return;
    const QSize fit = nat.scaled(r.size(), Qt::KeepAspectRatio);
    const QRect target(r.x() + (r.width() - fit.width()) / 2, r.y() + (r.height() - fit.height()) / 2, fit.width(), fit.height());
    if (svg_) {
        QSvgRenderer ren(data_);
        ren.render(&p, QRectF(target));
    } else {
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.drawImage(target, raster_);
    }
}

void ImageFigure::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    paintTo(p, rect());
}

QImage ImageFigure::render(const QSize& size) const
{
    QImage img(size, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::white);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    paintTo(p, QRect(QPoint(0, 0), size));
    return img;
}

ImageFigure* ImageFigure::fromJson(const QJsonObject& o)
{
    const QJsonObject im = o.value(QStringLiteral("image")).toObject();
    const QByteArray data = QByteArray::fromBase64(im.value(QStringLiteral("data")).toString().toLatin1());
    if (data.isEmpty()) return nullptr;
    auto* f = new ImageFigure(data, im.value(QStringLiteral("format")).toString().compare(QLatin1String("svg"), Qt::CaseInsensitive) == 0);
    if (!f->isValid()) { delete f; return nullptr; }
    return f;
}

QJsonObject ImageFigure::toJson(const QByteArray& data, bool svg, const QString& title)
{
    return QJsonObject{ { "title", title },
                        { "image", QJsonObject{ { "format", svg ? "svg" : "png" }, { "data", QString::fromLatin1(data.toBase64()) } } } };
}

int FigurePanel::count() const { return tabs_->count(); }

void FigurePanel::clearCurves()
{
    for (int i = tabs_->count() - 1; i >= 0; --i) {
        if (!qobject_cast<CurveWidget*>(tabs_->widget(i)) && !qobject_cast<ChrSceneWidget*>(tabs_->widget(i))
            && !qobject_cast<ImageFigure*>(tabs_->widget(i))) continue;
        QWidget* w = tabs_->widget(i);
        tabs_->removeTab(i);
        delete w;
    }
    updatePlaceholder();
}

void FigurePanel::updatePlaceholder()
{
    const bool empty = tabs_->count() == 0;
    tabs_->setVisible(!empty);
    placeholder_->setVisible(empty);
}

void FigurePanel::showPage(QWidget* page, const QString& title)
{
    int i = tabs_->indexOf(page);
    if (i < 0) i = tabs_->addTab(page, title);
    else tabs_->setTabText(i, title);
    tabs_->setCurrentIndex(i);
    updatePlaceholder();
}

void FigurePanel::addCurves(const CurveSpec& spec)
{
    auto* w = new CurveWidget(spec);
    lastCurves_ = w;
    const int i = tabs_->addTab(w, spec.title.isEmpty() ? tr("Courbe") : spec.title);
    tabs_->setCurrentIndex(i);
    updatePlaceholder();
}

bool FigurePanel::replaceCurvesJson(QWidget* page, const QJsonObject& o, QString* err)
{
    auto* w = qobject_cast<CurveWidget*>(page);
    const int i = w ? tabs_->indexOf(w) : -1;
    if (i < 0) { if (err) *err = tr("onglet de courbes introuvable"); return false; }
    CurveSpec spec;
    if (!CurveSpec::fromJson(o, spec, err)) return false;
    w->setSpec(spec);
    tabs_->setTabText(i, spec.title.isEmpty() ? tr("Courbe") : spec.title);
    tabs_->setCurrentIndex(i);
    return true;
}

QImage FigurePanel::thumbnailJson(const QJsonObject& o, int width, qreal dpr)
{
    if (ImageFigure::isImageJson(o)) {          // figure d'un programme externe : réduite en gardant ses proportions
        std::unique_ptr<ImageFigure> f(ImageFigure::fromJson(o));
        if (!f) return {};
        const QSize nat = f->naturalSize();
        const int h = nat.width() > 0 ? int(std::lround(width * double(nat.height()) / nat.width())) : int(width * 0.7);
        QImage img = f->render(QSize(int(std::lround(width * dpr)), int(std::lround(std::min(h, width) * dpr))));
        img.setDevicePixelRatio(dpr);
        return img;
    }
    CurveSpec spec;
    if (!CurveSpec::fromJson(o, spec)) return {};
    const CurveWidget w(spec);                  // jamais affiché : sert seulement à dessiner
    const QSize size = w.exportSize(QSize(width, int(std::lround(width * 0.55))));
    return w.renderHiDpi(size, dpr);
}

bool FigurePanel::addCurvesJson(const QJsonObject& o, QString* err)
{
    if (ImageFigure::isImageJson(o)) {
        ImageFigure* f = ImageFigure::fromJson(o);
        if (!f) { if (err) *err = tr("image illisible"); return false; }
        lastCurves_ = f;
        const QString title = o.value(QStringLiteral("title")).toString();
        const int i = tabs_->addTab(f, title.isEmpty() ? tr("Figure") : title);
        tabs_->setCurrentIndex(i);
        updatePlaceholder();
        return true;
    }
    CurveSpec spec;
    if (!CurveSpec::fromJson(o, spec, err)) return false;
    addCurves(spec);
    return true;
}

void FigurePanel::saveCurrent()
{
    QWidget* w = tabs_->currentWidget();
    if (!qobject_cast<CurveWidget*>(w) && !qobject_cast<ChrSceneWidget*>(w) && !qobject_cast<ImageFigure*>(w)) return;   // ex. onglet d'aide
    const QString pngFilter = tr("Image PNG (*.png)"), svgFilter = tr("Image vectorielle SVG (*.svg)");
    QString selected = pngFilter;
    QString path = QFileDialog::getSaveFileName(this, tr("Enregistrer la figure"), tabs_->tabText(tabs_->currentIndex()) + ".png",
                                                pngFilter + ";;" + svgFilter, &selected);
    if (path.isEmpty()) return;
    // Sans extension (ou extension inconnue), le filtre choisi décide.
    const QString suf = QFileInfo(path).suffix().toLower();
    if (suf != "png" && suf != "svg") path += (selected == svgFilter) ? ".svg" : ".png";
    QString err;
    if (!saveCurrentTo(path, &err))
        QMessageBox::warning(this, tr("Enregistrer la figure"), err);
}

bool FigurePanel::saveCurrentTo(const QString& path, QString* err) const
{
    QWidget* w = tabs_->currentWidget();
    auto* c = qobject_cast<CurveWidget*>(w);
    const QString title = tabs_->tabText(tabs_->currentIndex());
    if (auto* sc = qobject_cast<ChrSceneWidget*>(w)) {             // scène d'un modèle ChronoModel
        const QSize sz = sc->exportSize();
        bool ok = false;
        if (QFileInfo(path).suffix().compare("svg", Qt::CaseInsensitive) == 0) {
            const QByteArray svg = sc->renderSvg(sz, title);
            QFile f(path);
            ok = !svg.isEmpty() && f.open(QIODevice::WriteOnly) && f.write(svg) == svg.size();
        } else {
            const QImage img = sc->render(sz * 2);                  // PNG net : deux pixels par point de scène
            ok = !img.isNull() && img.save(path, "PNG");
        }
        if (!ok && err) *err = tr("Impossible d'écrire %1.").arg(path);
        return ok;
    }
    if (auto* im = qobject_cast<ImageFigure*>(w)) {                 // figure externe (R) : format d'origine gardé si possible
        const bool toSvg = QFileInfo(path).suffix().compare("svg", Qt::CaseInsensitive) == 0;
        QByteArray out;
        if (toSvg == im->isSvg()) out = im->data();
        else if (!toSvg) {                                         // SVG -> PNG : dessiné en double résolution
            QBuffer b(&out);
            b.open(QIODevice::WriteOnly);
            im->render(im->naturalSize() * 2).save(&b, "PNG");
        } else {                                                   // PNG -> SVG : image matricielle dans un SVG
            QBuffer b(&out);
            QSvgGenerator gen;
            gen.setOutputDevice(&b);
            gen.setSize(im->naturalSize());
            gen.setViewBox(QRect(QPoint(0, 0), im->naturalSize()));
            gen.setTitle(title);
            QPainter p(&gen);
            p.drawImage(QPoint(0, 0), im->render(im->naturalSize()));
            p.end();
        }
        QFile f(path);
        const bool ok = !out.isEmpty() && f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
        if (!ok && err) *err = tr("Impossible d'écrire %1.").arg(path);
        return ok;
    }
    if (!c) { if (err) *err = tr("Aucune figure à enregistrer."); return false; }
    const QSize size = c->exportSize(QSize(1600, 1000));
    if (QFileInfo(path).suffix().compare("svg", Qt::CaseInsensitive) == 0) {
        const QByteArray svg = c->renderSvg(c->exportSize(QSize(800, 500)), title);
        QFile f(path);
        if (svg.isEmpty() || !f.open(QIODevice::WriteOnly) || f.write(svg) != svg.size()) {
            if (err) *err = tr("Impossible d'écrire %1.").arg(path);
            return false;
        }
        return true;
    }
    const QImage img = c->render(size);
    if (img.isNull() || !img.save(path, "PNG")) { if (err) *err = tr("Impossible d'écrire %1.").arg(path); return false; }
    return true;
}

} // namespace seldon
