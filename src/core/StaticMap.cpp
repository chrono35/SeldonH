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


#include "StaticMap.h"

#include <QFont>
#include <QFontMetrics>
#include <QNetworkAccessManager>
#include <QNetworkDiskCache>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPainter>
#include <QPainterPath>
#include <QSet>
#include <QUrl>

#include <algorithm>
#include <cmath>

namespace seldon {
namespace geo {

namespace {
constexpr int kTile = 256;
constexpr double kMaxLat = 85.05112878;
QString keyOf(const TileKey& k) { return QStringLiteral("%1/%2/%3").arg(k.z).arg(k.x).arg(k.y); }
}

double lonToX(double lon, int z) { return (lon + 180.0) / 360.0 * kTile * std::pow(2.0, z); }

double latToY(double lat, int z)
{
    const double l = std::clamp(lat, -kMaxLat, kMaxLat) * M_PI / 180.0;
    return (1.0 - std::log(std::tan(l) + 1.0 / std::cos(l)) / M_PI) / 2.0 * kTile * std::pow(2.0, z);
}

double metersPerPixel(double lat, int z) { return 156543.03392 * std::cos(lat * M_PI / 180.0) / std::pow(2.0, z); }

QPointF MapView::toImage(double lat, double lon) const
{
    return QPointF(lonToX(lon, z) - cx + size.width() / 2.0, latToY(lat, z) - cy + size.height() / 2.0);
}

QVector<QPair<TileKey, QPoint>> MapView::tiles() const
{
    QVector<QPair<TileKey, QPoint>> out;
    const int n = 1 << z;
    const double left = cx - size.width() / 2.0, top = cy - size.height() / 2.0;
    const int x0 = int(std::floor(left / kTile)), x1 = int(std::floor((left + size.width() - 1) / kTile));
    const int y0 = std::max(0, int(std::floor(top / kTile))), y1 = std::min(n - 1, int(std::floor((top + size.height() - 1) / kTile)));
    for (int ty = y0; ty <= y1; ++ty)
        for (int tx = x0; tx <= x1; ++tx) {
            TileKey k{ z, ((tx % n) + n) % n, ty };             // le monde se répète en longitude
            out.append({ k, QPoint(int(std::round(tx * kTile - left)), int(std::round(ty * kTile - top))) });
        }
    return out;
}

MapView viewFor(const QVector<Place>& places, const QSize& size)
{
    MapView v;
    v.size = size;
    if (places.isEmpty()) return v;
    double s = 90, n = -90, w = 180, e = -180;
    auto grow = [&](double la, double lo) { s = std::min(s, la); n = std::max(n, la); w = std::min(w, lo); e = std::max(e, lo); };
    if (places.size() == 1) {
        const Place& p = places.first();
        if (p.box) { grow(p.south, p.west); grow(p.north, p.east); }
        grow(p.lat, p.lon);
        // Emprise minimale (≈ 1 km) : un point seul ou un très petit site reste lisible dans son environnement.
        const double half = 0.006;
        if (n - s < 2 * half) { const double m = (n + s) / 2; s = m - half; n = m + half; }
        if (e - w < 2 * half) { const double m = (e + w) / 2; w = m - half; e = m + half; }
    } else {
        for (const Place& p : places) grow(p.lat, p.lon);
    }
    const int margin = places.size() == 1 ? 30 : 50;          // épingles numérotées : place pour le numéro
    int z = 16;
    for (; z > 2; --z) {
        const double wpx = lonToX(e, z) - lonToX(w, z), hpx = latToY(s, z) - latToY(n, z);
        if (wpx + 2 * margin <= size.width() && hpx + 2 * margin <= size.height()) break;
    }
    v.z = z;
    v.cx = (lonToX(w, z) + lonToX(e, z)) / 2;
    v.cy = (latToY(n, z) + latToY(s, z)) / 2;
    return v;
}

QImage compose(const MapView& v, const std::function<QImage(const TileKey&)>& tile, const QVector<Place>& places)
{
    QImage img(v.size, QImage::Format_ARGB32_Premultiplied);
    img.fill(QColor(0xe5, 0xe3, 0xdf));
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    for (const auto& t : v.tiles()) {
        const QImage ti = tile(t.first);
        if (!ti.isNull()) p.drawImage(QRect(t.second, QSize(kTile, kTile)), ti);
    }
    // Épingles : rouge, bord blanc ; numéro si plusieurs lieux (même ordre que la fiche), nom si un seul.
    QFont f = p.font();
    f.setPixelSize(12);
    f.setBold(true);
    p.setFont(f);
    const QFontMetrics fm(f);
    for (int i = places.size() - 1; i >= 0; --i) {            // le premier (le plus probable) dessiné au-dessus
        const QPointF c = v.toImage(places[i].lat, places[i].lon);
        if (c.x() < -20 || c.y() < -20 || c.x() > v.size.width() + 20 || c.y() > v.size.height() + 20) continue;
        const double r = places.size() > 1 ? 10 : 8;
        QPainterPath pin;
        pin.moveTo(c);
        pin.lineTo(c + QPointF(-r * 0.75, -r * 1.6));
        pin.arcTo(QRectF(c.x() - r, c.y() - 2.6 * r, 2 * r, 2 * r), 220, -260);
        pin.closeSubpath();
        p.setPen(QPen(Qt::white, 2));
        p.setBrush(QColor(0xd0, 0x21, 0x2b));
        p.drawPath(pin);
        const QPointF head(c.x(), c.y() - 1.6 * r);
        if (places.size() > 1) {
            p.setPen(Qt::white);
            p.drawText(QRectF(head.x() - r, head.y() - r, 2 * r, 2 * r), Qt::AlignCenter, QString::number(i + 1));
        } else {
            p.setBrush(Qt::white);
            p.setPen(Qt::NoPen);
            p.drawEllipse(head, r * 0.35, r * 0.35);
            const QString name = places[i].name.isEmpty() ? places[i].label.section(QLatin1Char(','), 0, 0) : places[i].name;
            const QRectF box(c.x() + r + 4, head.y() - fm.height() / 2.0 - 3, fm.horizontalAdvance(name) + 10, fm.height() + 6);
            p.setBrush(QColor(255, 255, 255, 225));
            p.setPen(QPen(QColor(0, 0, 0, 90), 1));
            p.drawRoundedRect(box, 4, 4);
            p.setPen(Qt::black);
            p.drawText(box, Qt::AlignCenter, name);
        }
    }
    // Échelle (bas gauche) : 1, 2 ou 5 × 10^n mètres, au plus 120 points, à la latitude du centre.
    {
        const double lat = std::atan(std::sinh(M_PI * (1 - 2 * v.cy / (kTile * std::pow(2.0, v.z))))) * 180.0 / M_PI;
        const double mpp = metersPerPixel(lat, v.z);
        double len = 1;
        for (double m = 1; m < 2e7; m *= 10)
            for (double k : { 1.0, 2.0, 5.0 }) if (k * m / mpp <= 120) len = k * m;
        const double px = len / mpp;
        const QString t = len >= 1000 ? QStringLiteral("%1 km").arg(len / 1000) : QStringLiteral("%1 m").arg(len);
        QFont sf = p.font(); sf.setBold(false); sf.setPixelSize(11); p.setFont(sf);
        const QFontMetrics sm(sf);
        const QRectF bg(6, v.size.height() - 30, px + 16 + sm.horizontalAdvance(t) + 6, 24);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 200));
        p.drawRect(bg);
        p.setPen(QPen(Qt::black, 2));
        const double y = v.size.height() - 14;
        p.drawLine(QPointF(12, y), QPointF(12 + px, y));
        p.drawLine(QPointF(12, y - 5), QPointF(12, y + 1));
        p.drawLine(QPointF(12 + px, y - 5), QPointF(12 + px, y + 1));
        p.drawText(QPointF(18 + px, y + 4), t);
    }
    // Mention obligatoire (bas droite), toujours visible.
    {
        const QString t = QStringLiteral("© les contributeurs d'OpenStreetMap");
        QFont af = p.font(); af.setBold(false); af.setPixelSize(11); p.setFont(af);
        const QFontMetrics am(af);
        const QRectF r(v.size.width() - am.horizontalAdvance(t) - 10, v.size.height() - am.height() - 4, am.horizontalAdvance(t) + 10, am.height() + 4);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 210));
        p.drawRect(r);
        p.setPen(QColor(0x33, 0x33, 0x33));
        p.drawText(r, Qt::AlignCenter, t);
    }
    p.end();
    return img;
}

// --- Chargement des tuiles ---

StaticMap::StaticMap(QObject* parent) : QObject(parent) {}

void StaticMap::setCacheDir(const QString& dir)
{
    cacheDir_ = dir;
    if (nam_) { delete nam_; nam_ = nullptr; }
}

void StaticMap::abort()
{
    for (QNetworkReply* r : std::as_const(pending_)) { r->disconnect(this); r->abort(); r->deleteLater(); }
    pending_.clear();
}

void StaticMap::render(const QVector<Place>& places, const QString& contact, const QSize& size)
{
    abort();
    places_ = places;
    view_ = viewFor(places, size);
    got_.clear();
    failed_ = 0;
    lastError_.clear();
    if (!nam_) {
        nam_ = new QNetworkAccessManager(this);
        if (!cacheDir_.isEmpty()) {
            auto* cache = new QNetworkDiskCache(nam_);           // respecte Cache-Control, Expires et ETag du serveur
            cache->setCacheDirectory(cacheDir_);
            cache->setMaximumCacheSize(50LL * 1024 * 1024);
            nam_->setCache(cache);
        }
    }
    const auto tiles = view_.tiles();
    QSet<QString> asked;
    for (const auto& t : tiles) {
        const QString k = keyOf(t.first);
        if (asked.contains(k)) continue;
        asked.insert(k);
        QNetworkRequest req(QUrl(QStringLiteral("https://tile.openstreetmap.org/%1.png").arg(k)));
        req.setHeader(QNetworkRequest::UserAgentHeader, Geocoder::userAgent(contact));
        req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::PreferCache);
        req.setTransferTimeout(15000);
        QNetworkReply* r = nam_->get(req);
        pending_.append(r);
        connect(r, &QNetworkReply::finished, this, [this, r, k]() {
            r->deleteLater();
            pending_.removeOne(r);
            QImage im;
            if (r->error() == QNetworkReply::NoError) im.loadFromData(r->readAll(), "PNG");
            if (im.isNull()) { ++failed_; lastError_ = r->errorString(); }
            else got_.insert(k, im);
            if (pending_.isEmpty()) done();
        });
    }
    if (pending_.isEmpty()) done();
}

void StaticMap::done()
{
    if (got_.isEmpty()) {
        emit finished(QImage(), tr("Carte indisponible : tuiles d'OpenStreetMap non chargées (%1).")
                                    .arg(lastError_.isEmpty() ? tr("pas de connexion ?") : lastError_));
        return;
    }
    const QImage img = compose(view_, [this](const TileKey& k) { return got_.value(keyOf(k)); }, places_);
    emit finished(img, failed_ > 0 ? tr("%1 tuile(s) manquante(s) sur la carte.").arg(failed_) : QString());
}

} // namespace geo
} // namespace seldon
