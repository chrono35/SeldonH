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


// Carte statique d'OpenStreetMap (09/12/2026) : image d'un ou plusieurs lieux trouvés par le géocodage, assemblée à partir
// des tuiles de tile.openstreetmap.org, avec une épingle par lieu (numérotée s'il y en a plusieurs, dans l'ordre de la
// fiche), une échelle et la mention « © les contributeurs d'OpenStreetMap ». Montrée dans le panneau des graphiques.
//
// Règles du serveur de tuiles (https://operations.osmfoundation.org/policies/tiles/) : User-Agent propre à SeldonH
// (adresse du projet, et l'adresse de contact facultative), mention visible sur la carte, cache qui respecte les en-têtes du serveur (QNetworkDiskCache),
// seulement les tuiles de l'image demandée (pas de préchargement, pas de téléchargement pour le hors ligne).
//
// Calculs de projection et assemblage : fonctions libres, testables sans réseau.
#pragma once

#include "Geocoder.h"

#include <QImage>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QVector>

#include <functional>

class QNetworkAccessManager;
class QNetworkReply;

namespace seldon {
namespace geo {

struct TileKey {
    int z = 0, x = 0, y = 0;      // x déjà ramené dans [0, 2^z[
    bool operator==(const TileKey& o) const { return z == o.z && x == o.x && y == o.y; }
};

// Projection de Mercator (Web Mercator, tuiles de 256 points) : coordonnées en points du monde au zoom z.
double lonToX(double lon, int z);
double latToY(double lat, int z);
double metersPerPixel(double lat, int z);

// Cadrage : zoom et centre (points du monde) d'une image de taille `size`.
struct MapView {
    int    z = 2;
    double cx = 0, cy = 0;
    QSize  size;
    QPointF toImage(double lat, double lon) const;
    // Tuiles nécessaires, avec leur position (coin haut gauche) dans l'image.
    QVector<QPair<TileKey, QPoint>> tiles() const;
};
// Un lieu : son emprise (commune, site) si connue, sinon un voisinage ; plusieurs : tous les lieux. Zoom de 2 à 16.
MapView viewFor(const QVector<Place>& places, const QSize& size);
// Assemble l'image : tuiles fournies par `tile` (image nulle : fond gris), épingles, échelle, mention d'OpenStreetMap.
QImage compose(const MapView& v, const std::function<QImage(const TileKey&)>& tile, const QVector<Place>& places);

class StaticMap : public QObject {
    Q_OBJECT
public:
    explicit StaticMap(QObject* parent = nullptr);
    void setCacheDir(const QString& dir);
    // Charge les tuiles puis émet finished() (image nulle et message si aucune tuile n'a pu être lue).
    void render(const QVector<Place>& places, const QString& contact, const QSize& size = QSize(640, 420));
    void abort();
signals:
    void finished(const QImage& image, const QString& error);
private:
    void done();
    QNetworkAccessManager* nam_ = nullptr;
    QString                cacheDir_;
    QVector<Place>         places_;
    MapView                view_;
    QHash<QString, QImage> got_;
    QVector<QNetworkReply*> pending_;
    int                    failed_ = 0;
    QString                lastError_;
};

} // namespace geo
} // namespace seldon
