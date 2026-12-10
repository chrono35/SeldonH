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


// Géocodage par OpenStreetMap (Nominatim), 09/12/2026 : coordonnées géographiques d'un lieu nommé par l'utilisateur.
//
//   - demande directe (« coordonnées de Bibracte », pour un logiciel externe) : fiche de SeldonH, sans modèle de langage ;
//   - archéomagnétisme (« réduis au site de Saint-Aubin d'Angers ») : coordonnées trouvées ajoutées à la question, le
//     modèle de langage les recopie dans ReducGAD / ReducVGP / ReducVADM au lieu de les deviner.
//
// Règles du service public nominatim.openstreetmap.org (https://operations.osmfoundation.org/policies/nominatim/) :
// au plus une requête par seconde pour toute l'application, User-Agent qui identifie l'application, mention « © les
// contributeurs d'OpenStreetMap », résultats gardés en cache. Le cache (geocache.json, dossier de données de SeldonH) sert
// aussi hors ligne.
//
// Identification (10/12/2026) : la règle demande un User-Agent (ou un Referer) propre à l'application, pas d'adresse
// e-mail. Le User-Agent porte l'adresse du projet (projectUrl) : aucune saisie n'est demandée à l'utilisateur. Une adresse
// de contact facultative (Préférences, ou proposée au-delà de kManyLookups recherches d'un coup, par exemple pour remplir
// un tableau) s'y ajoute ; un courriel part aussi en paramètre email= (facultatif dans l'API de Nominatim).
//
// Analyse des textes et du JSON : fonctions libres, testables sans réseau.
#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVector>

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

namespace seldon {
namespace geo {

struct Place {
    QString name;          // nom court (« Angers »)
    QString label;         // nom complet (display_name : « Angers, Maine-et-Loire, Pays de la Loire, France »)
    QString kind;          // type OSM (« city », « archaeological_site »…)
    QString osmUrl;        // fiche du lieu sur openstreetmap.org (vérification sur la carte)
    double  lat = 0, lon = 0;   // WGS 84 (EPSG:4326), degrés décimaux : N et E positifs
    double  importance = 0;
    // Emprise du lieu (boundingbox de Nominatim : commune, site…) ; box faux si inconnue. Sert au cadrage de la carte.
    double  south = 0, north = 0, west = 0, east = 0;
    bool    box = false;
};

// Demande directe de coordonnées : nom du lieu, vide sinon. « coordonnées de Bibracte », « latitude et longitude du
// Mont Beuvray pour QGIS », « géolocalise l'abbaye de Cluny ». Pas pour des coordonnées déjà écrites (conversion : calculatrice)
// ni pour « les coordonnées de ces points / du tableau ».
QString placeAsked(const QString& text);
// Archéomagnétisme : lieux nommés comme site ou référence de la réduction (« réduis au site de Saint-Aubin d'Angers »,
// « mesurée à Rennes »), quand le texte ne donne pas déjà de coordonnées. Paris est exclu (référence par défaut de
// SeldonH, coordonnées fixées). Au plus 3 lieux.
QStringList sitesNamed(const QString& text);
// Texte d'archéomagnétisme (inclinaison, déclinaison, intensité, VGP, VADM, réduction…) : une demande de coordonnées y
// sert au calcul (sitesNamed), pas à une fiche seule.
bool amContext(const QString& text);
// Le texte contient déjà des coordonnées (« 47.47° N », « lat 47,47 », « 47° 28' »).
bool hasCoordinates(const QString& text);
// Adresse de contact acceptable pour le User-Agent (courriel ou adresse web). Facultative depuis le 10/12/2026.
bool contactValid(const QString& contact);
// Courriel (envoyé aussi en paramètre email= de Nominatim).
bool isEmail(const QString& contact);
// Adresse du projet, dans le User-Agent de chaque requête (identification exigée par OpenStreetMap).
inline constexpr const char* projectUrl = "https://github.com/chrono35/SeldonH";
// Au-delà de ce nombre de lieux à chercher d'un coup (hors cache), SeldonH propose de donner une adresse e-mail (facultatif).
inline constexpr int kManyLookups = 50;

// Réponse JSON (format jsonv2) de /search ; lieux dans l'ordre de Nominatim. err : JSON illisible.
QVector<Place> parseNominatim(const QByteArray& json, QString* err = nullptr);
// Lieux distincts : un résultat à moins de km d'un précédent est retiré (même lieu : commune et son contour…).
QVector<Place> distinct(const QVector<Place>& places, double km = 2.0);
double distanceKm(double lat1, double lon1, double lat2, double lon2);
QString cacheKey(const QString& query);
QString decimal(double v);                 // 6 décimales, point décimal
QString dms(double v, bool latitude);      // 47° 28' 16,3" N

// Cache des réponses (fichier JSON). Un lieu ne bouge pas : pas d'expiration ; la date est gardée.
class Cache {
public:
    explicit Cache(const QString& path = QString());
    bool find(const QString& query, QVector<Place>& out) const;
    void put(const QString& query, const QVector<Place>& places);
    QString path() const { return path_; }
private:
    void load();
    void save() const;
    QString path_;
    QHash<QString, QVector<Place>> map_;
    QHash<QString, QString> dates_;
};
// Nombre de lieux de la liste absents du cache (donc à demander à OpenStreetMap), doublons comptés une fois.
int uncachedCount(const Cache& cache, const QStringList& queries);

// Client Nominatim : file de lieux, une requête par seconde au plus (pour toute l'application), cache d'abord.
class Geocoder : public QObject {
    Q_OBJECT
public:
    explicit Geocoder(QObject* parent = nullptr);
    void setContact(const QString& contact) { contact_ = contact.trimmed(); }
    void setCachePath(const QString& path);
    // Cherche chaque lieu ; finished() une fois tous traités (y compris ceux du cache).
    void lookup(const QStringList& queries);
    void abort();
    bool busy() const { return busy_; }
    // « SeldonH/<version> (+https://github.com/chrono35/SeldonH) », avec « ; <contact> » si une adresse valide est donnée.
    static QString userAgent(const QString& contact = QString());
signals:
    void finished(const QHash<QString, QVector<seldon::geo::Place>>& results, const QStringList& errors);
private:
    void next();
    void send(const QString& q);
    QNetworkAccessManager* nam_ = nullptr;
    QTimer*                timer_ = nullptr;
    QPointer<QNetworkReply> reply_;
    Cache                  cache_;
    QString                contact_;
    QStringList            queue_, errors_;
    QHash<QString, QVector<Place>> results_;
    bool                   busy_ = false;
    static qint64          lastRequestMs_;   // dernière requête envoyée (horloge monotone), toutes instances confondues
    static QElapsedTimer&  clock();
};

} // namespace geo
} // namespace seldon
