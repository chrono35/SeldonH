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


#include "Geocoder.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <cmath>

namespace seldon {
namespace geo {

namespace {

const QRegularExpression::PatternOptions kCi = QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption;

// Nom propre : mots à majuscule reliés par de / du / des / la / le / sur / en / lès, d' ou l' (« Saint-Aubin d'Angers »,
// « Mont Beuvray », « Le Mans », « Villeneuve-lès-Avignon »), éventuellement suivi de « , Ville ». Aucun chiffre :
// « Rennes2025 » est un nom de courbe.
const QString kWord = QStringLiteral(R"([A-ZÀ-ÖØ-Ý][\p{L}'’\-]*)");
QString properNoun()
{
    const QString join = QStringLiteral(R"((?:\s+(?:(?:de|du|des|la|le|les|sur|sous|en|lès|lez)\s+)?(?:[dl]['’]\s*)?|\s*-\s*|\s+[dl]['’]\s*))");
    const QString phrase = QStringLiteral("%1(?:%2%1)*").arg(kWord, join);
    return QStringLiteral("(?<p>%1(?:\\s*,\\s*%1)?)(?![\\p{L}\\d])").arg(phrase);
}

// Mots qui ne sont pas des lieux (noms de méthodes, de logiciels, d'unités…).
bool notAPlace(const QString& p)
{
    static const QStringList stop = {
        "fisher", "bingham", "lambert", "zijderveld", "bayes", "gauss", "gaussienne", "chronomodel", "seldonh", "intcal",
        "marine", "shcal", "eurw", "gad", "vgp", "vadm", "kent", "thellier", "shaw", "molspin", "archéomag", "archeomag",
        "renarmag", "bc", "ad", "bp", "bce", "ce", "event", "events", "phase", "phases", "us", "i", "d", "f", "excel",
        "qgis", "google", "earth", "osm", "openstreetmap", "wgs", "lat", "lon", "nord", "sud", "est", "ouest" };
    const QString first = p.section(QRegularExpression(QStringLiteral(R"([\s,\-'’])")), 0, 0).toLower();
    return stop.contains(first) || stop.contains(p.toLower());
}

QString cleanPlace(QString p)
{
    p = p.trimmed();
    // Fin de phrase qui n'est pas le lieu : « … pour QGIS », « … en degrés décimaux », « … s'il te plaît ».
    static const QRegularExpression tail(QStringLiteral(
        R"(\s+(?:(?:sur\s+(?:la\s+|une\s+)?carte|on\s+(?:the\s+|a\s+)?map|pour|afin|en\s+d\.?m\.?s|en\s+dms|au\s+format|dans\s+(?:le|la|un|une|qgis|excel)|avec|stp|svp|merci|please|for)\b|en\s+degr|en\s+d[ée]cimal|in\s+decimal|s['’]il\s+(?:te|vous)).*$)"), kCi);
    p.remove(tail);
    p.remove(QRegularExpression(QStringLiteral(R"([\s\?\!\.;:…»"]+$)")));
    p.remove(QRegularExpression(QStringLiteral(R"(^[«"\s]+)")));
    // « le site archéologique de X », « la ville de X » : X (« l'abbaye de Cluny » reste entier : c'est un nom de lieu).
    static const QRegularExpression head(QStringLiteral(
        R"(^(?:(?:le|du|au)\s+)?(?:site(?:\s+arch[ée]ologique)?|ville|commune|village|localit[ée]|lieu(?:-dit)?)\s+(?:de\s+la\s+|de\s+l['’]|de\s+|du\s+|des\s+|d['’])?)"), kCi);
    p.remove(head);
    return p.trimmed();
}

bool looksLikePlace(const QString& p, bool requireCapital)
{
    if (p.isEmpty() || p.size() > 80) return false;
    if (p.contains(QRegularExpression(QStringLiteral(R"(\d)")))) return false;          // coordonnées, années, numéros
    if (!p.contains(QRegularExpression(QStringLiteral(R"(\p{L}{3,})"), QRegularExpression::UseUnicodePropertiesOption))) return false;
    static const QRegularExpression notPlace(QStringLiteral(
        R"(^(?:ce|cet|cette|ces|mes|tes|ses|nos|vos|leurs?|chaque|tou(?:s|tes?)|chacun\w*|plusieurs|r[ée]f[ée]rence|la\s+r[ée]f[ée]rence|site|lieu|point|points|[ée]chantillons?|mesures?|tableau|donn[ée]es|colonnes?|lignes?|fichier|carte|projet|mod[èe]le|courbe|structure|four|sol|ce\s+site|l['’][ée]chantillon|l['’]us|la\s+mesure|la\s+structure|this|these|each|my|the\s+(?:table|points|samples))\b)"), kCi);
    if (notPlace.match(p).hasMatch()) return false;
    if (requireCapital && !p.at(0).isUpper()) return false;
    return true;
}

} // namespace

QString placeAsked(const QString& text)
{
    const QString t = text.trimmed();
    if (t.isEmpty() || t.size() > 400) return QString();
    static const QRegularExpression re(QStringLiteral(
        R"((?:coordonn[ée]es(?:\s+(?:g[ée]ographiques|gps|wgs\s*-?\s*84))?|latitude(?:\s+et\s+(?:la\s+)?longitude)?|longitude(?:\s+et\s+(?:la\s+)?latitude)?|position\s+g[ée]ographique|g[ée]olocalis\w*|localise[rz]?|coordinates|latitude\s+and\s+longitude|o[ùu]\s+(?:se\s+)?(?:trouve|situe|est\s+situ[ée]e?)|where\s+is)\s+(?:(?:exactes?|pr[ée]cises?)\s+)?(?:de\s+la\s+|de\s+l['’]|du\s+|des\s+|de\s+|d['’]|of\s+(?:the\s+)?)?(?<lieu>[^?!\n]+))"), kCi);
    const QRegularExpressionMatch m = re.match(t);
    if (!m.hasMatch()) return QString();
    // « Où se trouve… » : seulement s'il s'agit de la carte (« sur la carte », coordonnées) ; sinon question libre.
    const QString head = m.captured(0).left(12).toLower();
    if ((head.startsWith(QStringLiteral("où")) || head.startsWith(QStringLiteral("ou ")) || head.startsWith(QStringLiteral("where")))
        && !t.contains(QRegularExpression(QStringLiteral(R"(carte|map|coordonn|latitude|gps)"), kCi)))
        return QString();
    const QString p = cleanPlace(m.captured(QStringLiteral("lieu")));
    // Nom sans majuscule (« coordonnées de bibracte ») : accepté si la demande ouvre le message (demande directe).
    const bool atStart = m.capturedStart(0) <= 30;
    if (!looksLikePlace(p, !atStart) || notAPlace(p)) return QString();
    return p;
}

bool hasCoordinates(const QString& text)
{
    static const QRegularExpression re(QStringLiteral(
        R"(\d+(?:[.,]\d+)?\s*°\s*(?:\d+\s*['’′]\s*)?(?:\d+(?:[.,]\d+)?\s*(?:''|"|″)\s*)?[NSEOW]\b|\b(?:lat(?:itude)?|lon(?:gitude)?)\s*[:=]?\s*-?\d+[.,]\d+|-?\d{1,2}[.,]\d{3,}\s*[,;/]\s*-?\d{1,3}[.,]\d{3,})"), kCi);
    return re.match(text).hasMatch();
}

bool amContext(const QString& text)
{
    static const QRegularExpression am(QStringLiteral(
        R"(arch[ée]omag|pal[ée]omag|inclinaison|d[ée]clinaison|intensit[ée]|\bvgp\b|\bvadm\b|r[ée]dui|r[ée]duction|reducgad|reducvgp|reducvadm)"), kCi);
    return am.match(text).hasMatch();
}

QStringList sitesNamed(const QString& text)
{
    if (!amContext(text) || hasCoordinates(text)) return {};
    const QString pn = properNoun();
    // Sensible à la casse pour le nom propre : options sans CaseInsensitive sur le nom, déclencheurs écrits en minuscules
    // ou avec majuscule initiale.
    static const QRegularExpression byNoun(QStringLiteral(
        R"((?:[Ss]ite|[Ll]ieu|[Vv]ille|[Cc]ommune|[Vv]illage|[Ll]ocalit[ée])\s+(?:de\s+la\s+|de\s+l['’]|de\s+|du\s+|des\s+|d['’])?%1)").arg(pn),
        QRegularExpression::UseUnicodePropertiesOption);
    static const QRegularExpression byVerb(QStringLiteral(
        R"((?:[Rr][ée]dui\w*|[Rr][ée]duction|[Mm]esur[ée]e?s?|[Pp]r[ée]lev[ée]e?s?|[Pp]r[ée]l[eè]vements?|[Ss]itu[ée]e?s?|[Ff]ouill[ée]e?s?|[Rr][ée]f[ée]rence)\b[^.\n]{0,40}?\s(?:à|a|au|en|vers|de|du|d['’])\s*(?:(?:site|lieu|ville)\s+(?:de\s+|du\s+|d['’]))?%1)").arg(pn),
        QRegularExpression::UseUnicodePropertiesOption);
    QStringList out;
    const QString asked = placeAsked(text);                  // « réduis aux coordonnées de Saint-Aubin »
    if (!asked.isEmpty() && asked.compare(QStringLiteral("Paris"), Qt::CaseInsensitive) != 0) out << asked;
    for (const QRegularExpression* re : { &byNoun, &byVerb }) {
        auto it = re->globalMatch(text);
        while (it.hasNext()) {
            const QString p = it.next().captured(QStringLiteral("p")).trimmed();
            if (p.isEmpty() || notAPlace(p) || !looksLikePlace(p, true)) continue;
            if (p.compare(QStringLiteral("Paris"), Qt::CaseInsensitive) == 0) continue;   // référence par défaut, fixée
            if (!out.contains(p, Qt::CaseInsensitive)) out << p;
        }
    }
    return out.mid(0, 3);
}

bool contactValid(const QString& contact)
{
    static const QRegularExpression mail(QStringLiteral(R"(^[^@\s]+@[^@\s]+\.[^@\s]+$)"));
    static const QRegularExpression web(QStringLiteral(R"(^https?://\S+\.\S+$)"), QRegularExpression::CaseInsensitiveOption);
    const QString c = contact.trimmed();
    return mail.match(c).hasMatch() || web.match(c).hasMatch();
}

bool isEmail(const QString& contact)
{
    static const QRegularExpression mail(QStringLiteral(R"(^[^@\s]+@[^@\s]+\.[^@\s]+$)"));
    return mail.match(contact.trimmed()).hasMatch();
}

int uncachedCount(const Cache& cache, const QStringList& queries)
{
    QStringList seen;
    int n = 0;
    for (const QString& q : queries) {
        const QString k = cacheKey(q);
        if (seen.contains(k)) continue;
        seen << k;
        QVector<Place> v;
        if (!cache.find(q, v)) ++n;
    }
    return n;
}

QVector<Place> parseNominatim(const QByteArray& json, QString* err)
{
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isArray()) {
        if (err) *err = pe.error != QJsonParseError::NoError ? pe.errorString() : QStringLiteral("réponse inattendue");
        return {};
    }
    QVector<Place> out;
    for (const QJsonValue& v : doc.array()) {
        const QJsonObject o = v.toObject();
        bool okLat = false, okLon = false;
        Place p;
        p.lat = o.value(QStringLiteral("lat")).toVariant().toString().toDouble(&okLat);
        p.lon = o.value(QStringLiteral("lon")).toVariant().toString().toDouble(&okLon);
        if (!okLat || !okLon || std::abs(p.lat) > 90 || std::abs(p.lon) > 180) continue;
        p.label = o.value(QStringLiteral("display_name")).toString();
        p.name = o.value(QStringLiteral("name")).toString();
        if (p.name.isEmpty()) p.name = p.label.section(QLatin1Char(','), 0, 0).trimmed();
        p.kind = o.value(QStringLiteral("type")).toString();
        p.importance = o.value(QStringLiteral("importance")).toDouble();
        const QJsonArray bb = o.value(QStringLiteral("boundingbox")).toArray();   // [sud, nord, ouest, est], en texte
        if (bb.size() == 4) {
            bool ok[4];
            const double v[4] = { bb[0].toVariant().toString().toDouble(&ok[0]), bb[1].toVariant().toString().toDouble(&ok[1]),
                                  bb[2].toVariant().toString().toDouble(&ok[2]), bb[3].toVariant().toString().toDouble(&ok[3]) };
            if (ok[0] && ok[1] && ok[2] && ok[3] && v[0] <= v[1] && v[2] <= v[3]) {
                p.south = v[0]; p.north = v[1]; p.west = v[2]; p.east = v[3]; p.box = true;
            }
        }
        const QString ot = o.value(QStringLiteral("osm_type")).toString();
        const qint64 oid = o.value(QStringLiteral("osm_id")).toVariant().toLongLong();
        if (!ot.isEmpty() && oid > 0) p.osmUrl = QStringLiteral("https://www.openstreetmap.org/%1/%2").arg(ot).arg(oid);
        out << p;
    }
    return out;
}

double distanceKm(double lat1, double lon1, double lat2, double lon2)
{
    const double r = M_PI / 180.0;
    const double dlat = (lat2 - lat1) * r, dlon = (lon2 - lon1) * r;
    const double a = std::sin(dlat / 2) * std::sin(dlat / 2)
                     + std::cos(lat1 * r) * std::cos(lat2 * r) * std::sin(dlon / 2) * std::sin(dlon / 2);
    return 6371.0 * 2 * std::atan2(std::sqrt(a), std::sqrt(1 - a));
}

QVector<Place> distinct(const QVector<Place>& places, double km)
{
    QVector<Place> out;
    for (const Place& p : places) {
        bool near = false;
        for (const Place& q : out) near = near || distanceKm(p.lat, p.lon, q.lat, q.lon) < km;
        if (!near) out << p;
    }
    return out;
}

QString cacheKey(const QString& query)
{
    return query.simplified().toLower().remove(QRegularExpression(QStringLiteral(R"([«»"?!.]+)"))).trimmed();
}

QString decimal(double v) { return QString::number(v, 'f', 6); }

QString dms(double v, bool latitude)
{
    const QChar hemi = latitude ? (v < 0 ? QLatin1Char('S') : QLatin1Char('N')) : (v < 0 ? QLatin1Char('O') : QLatin1Char('E'));
    double a = std::abs(v);
    int d = int(a);
    a = (a - d) * 60;
    int m = int(a);
    double s = std::round((a - m) * 600) / 10.0;               // dixième de seconde
    if (s >= 60) { s -= 60; ++m; }
    if (m >= 60) { m -= 60; ++d; }
    return QStringLiteral("%1° %2' %3\" %4").arg(d).arg(m, 2, 10, QLatin1Char('0'))
        .arg(QString::number(s, 'f', 1).replace(QLatin1Char('.'), QLatin1Char(',')), hemi);
}

// --- Cache ---

Cache::Cache(const QString& path) : path_(path) { load(); }

void Cache::load()
{
    map_.clear();
    dates_.clear();
    if (path_.isEmpty()) return;
    QFile f(path_);
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const QJsonObject e = it.value().toObject();
        QVector<Place> v;
        for (const QJsonValue& pv : e.value(QStringLiteral("lieux")).toArray()) {
            const QJsonObject o = pv.toObject();
            Place p;
            p.name = o.value("nom").toString(); p.label = o.value("libelle").toString(); p.kind = o.value("type").toString();
            p.osmUrl = o.value("osm").toString(); p.lat = o.value("lat").toDouble(); p.lon = o.value("lon").toDouble();
            p.importance = o.value("importance").toDouble();
            const QJsonArray bb = o.value("emprise").toArray();
            if (bb.size() == 4) { p.south = bb[0].toDouble(); p.north = bb[1].toDouble(); p.west = bb[2].toDouble(); p.east = bb[3].toDouble(); p.box = true; }
            v << p;
        }
        map_.insert(it.key(), v);
        dates_.insert(it.key(), e.value(QStringLiteral("date")).toString());
    }
}

void Cache::save() const
{
    if (path_.isEmpty()) return;
    QJsonObject root;
    for (auto it = map_.cbegin(); it != map_.cend(); ++it) {
        QJsonArray a;
        for (const Place& p : it.value()) {
            QJsonObject o{ { "nom", p.name }, { "libelle", p.label }, { "type", p.kind }, { "osm", p.osmUrl },
                           { "lat", p.lat }, { "lon", p.lon }, { "importance", p.importance } };
            if (p.box) o.insert(QStringLiteral("emprise"), QJsonArray{ p.south, p.north, p.west, p.east });
            a.append(o);
        }
        root.insert(it.key(), QJsonObject{ { "date", dates_.value(it.key()) }, { "lieux", a } });
    }
    QDir().mkpath(QFileInfo(path_).absolutePath());
    QSaveFile f(path_);
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    f.commit();
}

bool Cache::find(const QString& query, QVector<Place>& out) const
{
    const auto it = map_.constFind(cacheKey(query));
    if (it == map_.cend()) return false;
    out = it.value();
    return true;
}

void Cache::put(const QString& query, const QVector<Place>& places)
{
    const QString k = cacheKey(query);
    map_.insert(k, places);
    dates_.insert(k, QDateTime::currentDateTime().toString(Qt::ISODate));
    save();
}

// --- Geocoder ---

qint64 Geocoder::lastRequestMs_ = -1000000;

QElapsedTimer& Geocoder::clock()
{
    static QElapsedTimer t;
    if (!t.isValid()) t.start();
    return t;
}

Geocoder::Geocoder(QObject* parent) : QObject(parent)
{
    timer_ = new QTimer(this);
    timer_->setSingleShot(true);
    connect(timer_, &QTimer::timeout, this, &Geocoder::next);
}

void Geocoder::setCachePath(const QString& path) { cache_ = Cache(path); }

QString Geocoder::userAgent(const QString& contact)
{
    const QString v = QCoreApplication::applicationVersion().isEmpty() ? QStringLiteral("1") : QCoreApplication::applicationVersion();
    QString id = QStringLiteral("+") + QLatin1String(projectUrl);
    if (contactValid(contact)) id += QStringLiteral("; ") + contact.trimmed();
    return QStringLiteral("SeldonH/%1 (%2)").arg(v, id);
}

void Geocoder::lookup(const QStringList& queries)
{
    abort();
    queue_ = queries;
    results_.clear();
    errors_.clear();
    busy_ = true;
    next();
}

void Geocoder::abort()
{
    timer_->stop();
    if (reply_) { reply_->disconnect(this); reply_->abort(); reply_->deleteLater(); reply_ = nullptr; }
    queue_.clear();
    busy_ = false;
}

void Geocoder::next()
{
    while (!queue_.isEmpty()) {
        QVector<Place> cached;
        if (cache_.find(queue_.first(), cached)) { results_.insert(queue_.takeFirst(), cached); continue; }
        const qint64 wait = 1100 - (clock().elapsed() - lastRequestMs_);   // une requête par seconde au plus
        if (wait > 0) { timer_->start(int(wait)); return; }
        send(queue_.takeFirst());
        return;
    }
    busy_ = false;
    emit finished(results_, errors_);
}

void Geocoder::send(const QString& q)
{
    if (!nam_) nam_ = new QNetworkAccessManager(this);
    QUrl url(QStringLiteral("https://nominatim.openstreetmap.org/search"));
    QUrlQuery uq;
    uq.addQueryItem(QStringLiteral("q"), q);
    uq.addQueryItem(QStringLiteral("format"), QStringLiteral("jsonv2"));
    uq.addQueryItem(QStringLiteral("limit"), QStringLiteral("5"));
    uq.addQueryItem(QStringLiteral("accept-language"), QStringLiteral("fr"));
    if (isEmail(contact_)) uq.addQueryItem(QStringLiteral("email"), contact_);   // facultatif (conseillé si beaucoup de requêtes)
    url.setQuery(uq);
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, userAgent(contact_));
    req.setTransferTimeout(15000);
    lastRequestMs_ = clock().elapsed();
    reply_ = nam_->get(req);
    QNetworkReply* r = reply_;
    connect(r, &QNetworkReply::finished, this, [this, r, q]() {
        r->deleteLater();
        if (r != reply_) return;
        reply_ = nullptr;
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (r->error() != QNetworkReply::NoError) {
            errors_ << (status == 403 || status == 429
                        ? tr("« %1 » : OpenStreetMap a refusé la requête (code %2) ; réessayez plus tard.").arg(q).arg(status)
                        : tr("« %1 » : OpenStreetMap injoignable (%2).").arg(q, r->errorString()));
        } else {
            QString err;
            const QVector<Place> places = parseNominatim(r->readAll(), &err);
            if (!err.isEmpty()) errors_ << tr("« %1 » : réponse illisible (%2).").arg(q, err);
            else { results_.insert(q, places); if (!places.isEmpty()) cache_.put(q, places); }   // introuvable : pas gardé (faute de frappe)
        }
        next();
    });
}

} // namespace geo
} // namespace seldon
