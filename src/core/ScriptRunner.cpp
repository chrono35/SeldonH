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


#include "ScriptRunner.h"

#include "Calculator.h"
#include "RRunner.h"
#include "../methods/common/DataTable.h"
#include "../methods/common/TextUtil.h"

#include <QElapsedTimer>
#include <QJSEngine>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QRegularExpression>
#include <QVariantList>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>

namespace seldon {
namespace script {

namespace {

constexpr int kMaxText = 20000;          // caractères de print()
constexpr int kMaxRows = 10000;          // lignes d'un tableau résultat
constexpr int kMaxTables = 8;
constexpr int kMaxPlots = 8;           // graphiques d'un programme
constexpr int kPromptBudget = 6000;      // caractères des résultats envoyés au modèle
constexpr int kShownRows = 300;          // lignes affichées dans la fiche (toutes dans l'export CSV)

std::mutex gInputMutex;
Input gInput;
bool gHasInput = false;

const double kDeg = M_PI / 180.0;

// Une case du tableau → valeur JavaScript : nombre (virgule ou point décimal), booléen, null, ou texte.
QJsonValue cellValue(QString s)
{
    s = s.trimmed();
    if (s.size() >= 2 && s.startsWith(QLatin1Char('"')) && s.endsWith(QLatin1Char('"'))) s = s.mid(1, s.size() - 2).trimmed();
    if (s.isEmpty()) return QJsonValue(QJsonValue::Null);
    const QString l = s.toLower();
    if (l == QLatin1String("na") || l == QLatin1String("nan") || l == QLatin1String("n/a") || l == QLatin1String("null")
        || l == QLatin1String("-") || l == QLatin1String("—"))
        return QJsonValue(QJsonValue::Null);
    if (l == QLatin1String("vrai") || l == QLatin1String("true")) return true;
    if (l == QLatin1String("faux") || l == QLatin1String("false")) return false;
    static const QRegularExpression num(QStringLiteral(R"(^[-+−]?(?:\d+(?:[.,]\d*)?|[.,]\d+)(?:[eE][-+]?\d+)?$)"));
    if (num.match(s).hasMatch()) {
        QString t = s;
        t.replace(QChar(0x2212), QLatin1Char('-')).replace(QLatin1Char(','), QLatin1Char('.'));
        bool ok = false;
        const double d = t.toDouble(&ok);
        if (ok && std::isfinite(d)) return d;
    }
    return s;
}

// En-têtes → clés uniques (« dec », « dec_2 »…) ; en-tête vide → « col_N ».
QStringList uniqueKeys(const QStringList& headers)
{
    QStringList keys;
    for (int i = 0; i < headers.size(); ++i) {
        QString base = headers[i].trimmed();
        if (base.size() >= 2 && base.startsWith(QLatin1Char('"')) && base.endsWith(QLatin1Char('"'))) base = base.mid(1, base.size() - 2).trimmed();
        if (base.isEmpty()) base = QStringLiteral("col_%1").arg(i + 1);
        QString k = base;
        for (int n = 2; keys.contains(k); ++n) k = QStringLiteral("%1_%2").arg(base).arg(n);
        keys << k;
    }
    return keys;
}

QJsonObject tableJson(const Input& in)
{
    const QStringList keys = uniqueKeys(in.headers);
    QJsonArray rows, cells;
    for (const QStringList& r : in.rows) {
        QJsonObject o;
        QJsonArray c;
        for (int i = 0; i < keys.size(); ++i) {
            const QString s = i < r.size() ? r[i] : QString();
            o[keys[i]] = cellValue(s);
            c.append(s);
        }
        rows.append(o);
        cells.append(c);
    }
    return QJsonObject{ { "title", in.title }, { "headers", QJsonArray::fromStringList(keys) },
                        { "columns", QJsonArray::fromStringList(in.headers) }, { "rows", rows }, { "cells", cells } };
}

QVector<double> numbers(const QJSValue& v)
{
    QVector<double> out;
    if (!v.isArray()) return out;
    const int n = v.property(QStringLiteral("length")).toInt();
    out.reserve(n);
    for (int i = 0; i < n; ++i) {
        const QJSValue e = v.property(quint32(i));
        out << ((e.isNull() || e.isUndefined()) ? std::nan("") : e.toNumber());
    }
    return out;
}

// Fonctions de SeldonH visibles du programme (objet « seldon »). Les méthodes « _print » et « _table » servent aux
// fonctions print() et show().
class Api : public QObject {
    Q_OBJECT
public:
    QJSEngine* engine = nullptr;
    Output*    out = nullptr;

    Q_INVOKABLE QJSValue calc(const QString& expr)
    {
        const QVector<Calculator::Line> lines = calc_.evaluate(expr);
        if (lines.isEmpty()) { engine->throwError(QStringLiteral("seldon.calc : formule vide")); return {}; }
        const Calculator::Line& l = lines.last();
        if (!l.ok) { engine->throwError(QStringLiteral("seldon.calc(« %1 ») : %2").arg(expr, l.error)); return {}; }
        if (!l.plot.isEmpty()) addPlot(l.plot);           // seldon.calc("hist([…])") : le graphique n'est plus perdu
        if (l.parts.isEmpty() && l.uncertainty == 0.0) return QJSValue(l.value);
        QJSValue o = engine->newObject();
        o.setProperty(QStringLiteral("value"), l.value);
        if (l.uncertainty > 0) o.setProperty(QStringLiteral("error"), l.uncertainty);
        for (const auto& p : l.parts) o.setProperty(p.first, p.second);
        return o;
    }

    // Moyenne de Fisher de directions (degrés) : vecteurs unitaires sommés, R, k = (N − 1)/(N − R),
    // α95 = acos(1 − (N − R)/R · ((1/p)^(1/(N−1)) − 1)), p = 0,05 par défaut.
    Q_INVOKABLE QJSValue fisher(const QJSValue& incs, const QJSValue& decs, double p = 0.05)
    {
        const QVector<double> I = numbers(incs), D = numbers(decs);
        if (I.size() != D.size()) { engine->throwError(QStringLiteral("seldon.fisher : listes d'inclinaisons et de déclinaisons de longueurs différentes")); return {}; }
        double x = 0, y = 0, z = 0;
        int n = 0;
        for (int i = 0; i < I.size(); ++i) {
            if (!std::isfinite(I[i]) || !std::isfinite(D[i])) continue;
            const double ci = std::cos(I[i] * kDeg);
            x += ci * std::cos(D[i] * kDeg);
            y += ci * std::sin(D[i] * kDeg);
            z += std::sin(I[i] * kDeg);
            ++n;
        }
        if (n < 2) { engine->throwError(QStringLiteral("seldon.fisher : au moins deux directions sont nécessaires")); return {}; }
        if (!(p > 0 && p < 1)) p = 0.05;
        const double R = std::sqrt(x * x + y * y + z * z);
        QJSValue o = engine->newObject();
        o.setProperty(QStringLiteral("n"), n);
        o.setProperty(QStringLiteral("R"), R);
        double dec = std::atan2(y, x) / kDeg;
        if (dec < 0) dec += 360.0;
        o.setProperty(QStringLiteral("inc"), std::asin(std::clamp(z / R, -1.0, 1.0)) / kDeg);
        o.setProperty(QStringLiteral("dec"), dec);
        o.setProperty(QStringLiteral("k"), n > R ? (n - 1) / (n - R) : std::numeric_limits<double>::infinity());
        const double c = 1.0 - (n - R) / R * (std::pow(1.0 / p, 1.0 / (n - 1)) - 1.0);
        o.setProperty(QStringLiteral("a95"), c >= -1.0 ? std::acos(std::min(1.0, c)) / kDeg : std::nan(""));
        return o;
    }

    Q_INVOKABLE QJSValue stats(const QJSValue& values)
    {
        QVector<double> v;
        for (double d : numbers(values)) if (std::isfinite(d)) v << d;
        QJSValue o = engine->newObject();
        o.setProperty(QStringLiteral("n"), int(v.size()));
        if (v.isEmpty()) return o;
        double s = 0;
        for (double d : v) s += d;
        const double m = s / v.size();
        double ss = 0;
        for (double d : v) ss += (d - m) * (d - m);
        std::sort(v.begin(), v.end());
        const qsizetype h = v.size() / 2;
        o.setProperty(QStringLiteral("sum"), s);
        o.setProperty(QStringLiteral("mean"), m);
        o.setProperty(QStringLiteral("sd"), v.size() > 1 ? std::sqrt(ss / (v.size() - 1)) : std::nan(""));
        o.setProperty(QStringLiteral("median"), v.size() % 2 ? v[h] : (v[h - 1] + v[h]) / 2.0);
        o.setProperty(QStringLiteral("min"), v.first());
        o.setProperty(QStringLiteral("max"), v.last());
        return o;
    }

    // Graphiques (02/12/2026) : mêmes tracés que la calculatrice (hist, courbe, nuage, boxplot), sur des valeurs lues dans
    // « table » par le programme (le modèle ne recopie pas les données). Options : objet JavaScript facultatif.
    //   seldon.hist(valeurs, { n: 8 } | { h: 2 }, min, max, titre | title, x | xlabel)  → effectifs par classe
    //   seldon.courbe(x, y [, ey] [, options]), seldon.nuage(x, y [, options])        → nombre de points
    //   seldon.boxplot([a, b, …] [, { noms: ["A", "B"], titre }])                       → médianes
    Q_INVOKABLE QJSValue hist(const QJSValue& values, const QJSValue& opts = QJSValue())
    {
        if (!values.isArray()) { engine->throwError(QStringLiteral("seldon.hist : la première donnée doit être une liste de valeurs")); return {}; }
        QString e = QStringLiteral("hist(") + listText(values);
        if (opts.isNumber()) e += QStringLiteral("; n = %1").arg(num(opts.toNumber()));    // seldon.hist(v, 8)
        for (const char* k : { "n", "h", "min", "max" }) {
            const QJSValue v = opts.isObject() ? opts.property(QString::fromLatin1(k)) : QJSValue();
            if (v.isNumber()) e += QStringLiteral("; %1 = %2").arg(QString::fromLatin1(k), num(v.toNumber()));
        }
        return graph(QStringLiteral("seldon.hist"), e + QLatin1Char(')'), opts, QStringLiteral("Histogramme"), QStringLiteral("Effectif"));
    }
    Q_INVOKABLE QJSValue courbe(const QJSValue& x, const QJSValue& y, const QJSValue& c = QJSValue(), const QJSValue& d = QJSValue())
    {
        return xy(QStringLiteral("courbe"), x, y, c, d);
    }
    Q_INVOKABLE QJSValue nuage(const QJSValue& x, const QJSValue& y, const QJSValue& c = QJSValue(), const QJSValue& d = QJSValue())
    {
        return xy(QStringLiteral("nuage"), x, y, c, d);
    }
    Q_INVOKABLE QJSValue boxplot(const QJSValue& groups, const QJSValue& opts = QJSValue())
    {
        if (!groups.isArray()) { engine->throwError(QStringLiteral("seldon.boxplot : donne une liste de listes de valeurs, ex. seldon.boxplot([a, b])")); return {}; }
        const int n = groups.property(QStringLiteral("length")).toInt();
        QStringList parts;
        if (n > 0 && !groups.property(0u).isArray()) parts << listText(groups);      // une seule liste
        else for (int i = 0; i < n; ++i) parts << listText(groups.property(quint32(i)));
        if (parts.isEmpty()) { engine->throwError(QStringLiteral("seldon.boxplot : aucune liste")); return {}; }
        QJSValue r = graph(QStringLiteral("seldon.boxplot"), QStringLiteral("boxplot(%1)").arg(parts.join(QStringLiteral("; "))), opts,
                           QStringLiteral("Boîtes à moustaches"), QString());
        // Noms des boîtes donnés par le programme (sinon « série 1 », « série 2 »… de la calculatrice).
        const QJSValue names = opts.isObject() ? (opts.hasProperty(QStringLiteral("noms")) ? opts.property(QStringLiteral("noms"))
                                                                                          : opts.property(QStringLiteral("names")))
                                               : QJSValue();
        if (names.isArray() && !out->plots.isEmpty()) {
            QJsonObject pl = out->plots.last();
            QJsonArray boxes = pl.value("boxes").toArray();
            const int m = names.property(QStringLiteral("length")).toInt();
            for (int i = 0; i < boxes.size() && i < m; ++i) {
                QJsonObject bx = boxes[i].toObject();
                bx["name"] = names.property(quint32(i)).toString();
                boxes[i] = bx;
            }
            pl["boxes"] = boxes;
            out->plots.last() = pl;
        }
        return r;
    }

    Q_INVOKABLE void seed(double s) { rng_.seed(std::uint64_t(std::llround(std::abs(s)))); }
    Q_INVOKABLE double random() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng_); }
    Q_INVOKABLE double normal(double m = 0.0, double s = 1.0) { return std::normal_distribution<double>(m, s)(rng_); }

    Q_INVOKABLE void _print(const QString& s)
    {
        if (out->text.size() >= kMaxText) { out->truncated = true; return; }
        out->text += s + QLatin1Char('\n');
        if (out->text.size() > kMaxText) { out->text.truncate(kMaxText); out->truncated = true; }
    }

    Q_INVOKABLE void _table(const QJSValue& headers, const QJSValue& rows)
    {
        if (out->tables.size() >= kMaxTables) { out->truncated = true; return; }
        Grid g;
        for (const QVariant& h : headers.toVariant().toList()) g.headers << h.toString();
        const QVariantList rs = rows.toVariant().toList();
        for (const QVariant& r : rs) {
            if (g.rows.size() >= kMaxRows) { out->truncated = true; break; }
            QStringList cells;
            for (const QVariant& c : r.toList()) cells << c.toString();
            g.rows << cells;
        }
        out->tables << g;
    }

private:
    static QString num(double v) { return QString::number(v, 'g', 15); }

    // Liste JavaScript → liste de la calculatrice « [1.5; 2; …] » ; null, textes et non-nombres ignorés.
    QString listText(const QJSValue& v) const
    {
        QStringList items;
        for (double d : numbers(v)) if (std::isfinite(d)) items << num(d);
        return QLatin1Char('[') + items.join(QStringLiteral("; ")) + QLatin1Char(']');
    }

    void addPlot(const QJsonObject& p)
    {
        if (out->plots.size() >= kMaxPlots) { out->truncated = true; return; }
        out->plots << p;
    }

    // Évalue la formule de graphique, garde le tracé (titre et libellés donnés par le programme) et rend le résultat
    // (effectifs, médianes, nombre de points).
    QJSValue graph(const QString& who, const QString& expr, const QJSValue& opts, const QString& defTitle, const QString& ylabelDefault)
    {
        Calculator c;
        const QVector<Calculator::Line> lines = c.evaluate(expr);
        if (lines.isEmpty() || !lines.last().ok) {
            engine->throwError(QStringLiteral("%1 : %2").arg(who, lines.isEmpty() ? QStringLiteral("aucun résultat") : lines.last().error));
            return {};
        }
        const Calculator::Line& l = lines.last();
        QJsonObject pl = l.plot;
        auto opt = [&](const char* a, const char* b) {
            if (!opts.isObject()) return QString();
            for (const char* k : { a, b }) {
                if (!k) continue;
                const QJSValue v = opts.property(QString::fromLatin1(k));
                if (v.isString() && !v.toString().trimmed().isEmpty()) return v.toString().trimmed();
            }
            return QString();
        };
        const QString title = opt("titre", "title"), xl = opt("x", "xlabel"), yl = opt("y", "ylabel");
        if (!title.isEmpty()) pl["title"] = title;
        else if (!xl.isEmpty()) pl["title"] = QStringLiteral("%1 (%2)").arg(defTitle, xl);
        else pl["title"] = defTitle;
        // Libellés de la calculatrice tirés du texte de la formule (« valeurs », « x ») : remplacés s'ils sont donnés.
        if (!xl.isEmpty()) pl["xlabel"] = xl;
        if (!yl.isEmpty()) pl["ylabel"] = yl;
        else if (!ylabelDefault.isEmpty() && !pl.contains("ylabel")) pl["ylabel"] = ylabelDefault;
        if (!pl.isEmpty()) addPlot(pl);
        if (!l.details.isEmpty()) _print(QStringLiteral("%1 : %2").arg(who, l.details));
        if (l.isMatrix()) {
            QJSValue a = engine->newArray(uint(l.matrix.size()));
            for (int i = 0; i < l.matrix.size(); ++i) a.setProperty(quint32(i), l.matrix[i]);
            return a;
        }
        return QJSValue(l.value);
    }

    // courbe / nuage : (x, y), (x, y, ey), (x, y, ex, ey), chacun suivi d'un objet d'options facultatif.
    QJSValue xy(const QString& f, const QJSValue& x, const QJSValue& y, const QJSValue& c, const QJSValue& d)
    {
        const QString who = QStringLiteral("seldon.") + f;
        if (!x.isArray() || !y.isArray()) { engine->throwError(QStringLiteral("%1 : x et y doivent être des listes").arg(who)); return {}; }
        QString e = QStringLiteral("%1(%2; %3").arg(f, listText(x), listText(y));
        QJSValue opts;
        auto err = [&](const QJSValue& v) { return v.isArray() ? listText(v) : num(v.toNumber()); };
        const bool cIsErr = c.isArray() || c.isNumber(), dIsErr = d.isArray() || d.isNumber();
        if (cIsErr && dIsErr) { e += QStringLiteral("; %1; %2").arg(err(c), err(d)); }
        else if (cIsErr) { e += QStringLiteral("; %1").arg(err(c)); opts = d; }
        else opts = c;
        if (f == QLatin1String("nuage") && (cIsErr || dIsErr)) e = QStringLiteral("courbe") + e.mid(f.size());   // points + erreurs
        return graph(who, e + QLatin1Char(')'), opts, f == QLatin1String("nuage") ? QStringLiteral("Nuage de points") : QStringLiteral("Courbe"), QString());
    }

    Calculator calc_;
    std::mt19937_64 rng_{ 1 };
};

// Fonctions globales écrites en JavaScript (mise en texte des valeurs, show()).
const char* const kPrelude = R"JS(
(function (g) {
    var api = g.seldon;
    function cell(v) {
        if (v === null || v === undefined) return "";
        if (typeof v === "number") return String(v);
        if (typeof v === "object") return JSON.stringify(v);
        return String(v);
    }
    function text(v) { return (v !== null && typeof v === "object") ? JSON.stringify(v) : String(v); }
    g.print = function () { api._print(Array.prototype.map.call(arguments, text).join(" ")); };
    g.show = function (x, headers) {
        if (Array.isArray(x)) {
            if (x.length && Array.isArray(x[0])) {
                var h = headers || x[0].map(function (_, i) { return "col_" + (i + 1); });
                api._table(h.map(String), x.map(function (r) { return r.map(cell); }));
            } else {
                var keys = headers ? headers.slice() : [];
                if (!headers) x.forEach(function (o) {
                    if (o !== null && typeof o === "object") Object.keys(o).forEach(function (k) { if (keys.indexOf(k) < 0) keys.push(k); });
                });
                if (!keys.length) { api._table(["valeur"], x.map(function (v) { return [cell(v)]; })); return; }
                api._table(keys.map(String), x.map(function (o) {
                    return keys.map(function (k) { return cell(o === null || o === undefined ? null : o[k]); });
                }));
            }
        } else if (x !== null && typeof x === "object") {
            var ks = Object.keys(x);
            api._table(["nom", "valeur"], ks.map(function (k) { return [k, cell(x[k])]; }));
        } else {
            g.print(x);
        }
    };
    Math.random = function () { return api.random(); };
})(this);
)JS";

QString csvField(const QString& s)
{
    if (s.contains(QLatin1Char(';')) || s.contains(QLatin1Char('"')) || s.contains(QLatin1Char('\n')))
        return QLatin1Char('"') + QString(s).replace(QLatin1String("\""), QLatin1String("\"\"")) + QLatin1Char('"');
    return s;
}

QString csvOf(const Grid& g)
{
    QString csv;
    auto line = [&](const QStringList& cells) {
        QStringList f;
        for (const QString& c : cells) f << csvField(c);
        csv += f.join(QLatin1Char(';')) + QStringLiteral("\r\n");
    };
    line(g.headers);
    for (const QStringList& r : g.rows) line(r);
    return csv;
}

QString csvLink(const Grid& g, const QString& label)
{
    const QByteArray b64 = csvOf(g).toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    return QStringLiteral("<p><a href=\"seldon://tablecsv?data=%1\">%2</a></p>").arg(QString::fromLatin1(b64), label.toHtmlEscaped());
}

bool numericText(const QString& s)
{
    return cellValue(s).isDouble();
}

QString gridHtml(const Grid& g, int maxRows, const QVector<bool>& hide = {})
{
    QString h = QStringLiteral("<table border='1' cellspacing='0' cellpadding='3'><tr>");
    for (int i = 0; i < g.headers.size(); ++i)
        if (i >= hide.size() || !hide[i]) h += QStringLiteral("<th>%1</th>").arg(g.headers[i].toHtmlEscaped());
    h += QStringLiteral("</tr>");
    const int n = std::min<int>(g.rows.size(), maxRows);
    for (int r = 0; r < n; ++r) {
        h += QStringLiteral("<tr>");
        for (int i = 0; i < g.headers.size(); ++i) {
            if (i < hide.size() && hide[i]) continue;
            QString c = i < g.rows[r].size() ? g.rows[r][i].trimmed() : QString();
            if (c.size() >= 2 && c.startsWith(QLatin1Char('"')) && c.endsWith(QLatin1Char('"'))) c = c.mid(1, c.size() - 2);
            h += numericText(c) ? QStringLiteral("<td align='right'>%1</td>").arg(c.toHtmlEscaped())
                                : QStringLiteral("<td>%1</td>").arg(c.toHtmlEscaped());
        }
        h += QStringLiteral("</tr>");
    }
    h += QStringLiteral("</table>");
    if (g.rows.size() > n)
        h += QStringLiteral("<p><small>%1 premières lignes sur %2 ; toutes sont dans l'export CSV.</small></p>").arg(n).arg(g.rows.size());
    return h;
}

QString gridText(const Grid& g, int budget, bool* cut)
{
    QString s = g.headers.join(QLatin1Char('\t')) + QLatin1Char('\n');
    for (int r = 0; r < g.rows.size(); ++r) {
        const QString line = g.rows[r].join(QLatin1Char('\t')) + QLatin1Char('\n');
        if (s.size() + line.size() > budget) {
            s += QStringLiteral("… (%1 lignes de plus, affichées à l'utilisateur)\n").arg(g.rows.size() - r);
            if (cut) *cut = true;
            break;
        }
        s += line;
    }
    return s;
}

} // namespace

QStringList columnKeys(const QStringList& headers) { return uniqueKeys(headers); }

QString plainCell(const QString& cell)
{
    const QJsonValue v = cellValue(cell);
    if (v.isNull()) return {};
    if (v.isBool()) return v.toBool() ? QStringLiteral("TRUE") : QStringLiteral("FALSE");
    if (v.isDouble()) {
        QString t = cell.trimmed();
        if (t.size() >= 2 && t.startsWith(QLatin1Char('"')) && t.endsWith(QLatin1Char('"'))) t = t.mid(1, t.size() - 2).trimmed();
        return t.replace(QChar(0x2212), QLatin1Char('-')).replace(QLatin1Char(','), QLatin1Char('.'));
    }
    QString t = v.toString();
    t.replace(QLatin1Char('\t'), QLatin1Char(' ')).replace(QLatin1Char('\n'), QLatin1Char(' ')).replace(QLatin1Char('\r'), QLatin1Char(' '));
    return t;
}

void setInput(const Input& in)
{
    std::lock_guard<std::mutex> l(gInputMutex);
    gInput = in;
    gHasInput = in.isValid();
}

void clearInput()
{
    std::lock_guard<std::mutex> l(gInputMutex);
    gInput = Input();
    gHasInput = false;
}

bool hasInput()
{
    {
        std::lock_guard<std::mutex> l(gInputMutex);
        if (gHasInput) return true;
    }
    return datatable::hasCurrent();
}

bool hasOwnInput()
{
    std::lock_guard<std::mutex> l(gInputMutex);
    return gHasInput;
}

QString digest(const Input& in, int budget)
{
    if (!in.isValid()) return {};
    const QStringList keys = uniqueKeys(in.headers);
    QString s = QStringLiteral("[Données gardées par SeldonH pour les programmes : « %1 », %2 ligne(s). Le programme les lit dans "
                               "« table » (table.rows : un objet par ligne). Colonnes (clés exactes) : %3\nPremières lignes :\n")
                    .arg(in.title).arg(in.rows.size()).arg(keys.join(QStringLiteral(" | ")));
    for (int r = 0; r < in.rows.size() && r < 5; ++r) {
        const QString line = in.rows[r].join(QLatin1Char('\t')) + QLatin1Char('\n');
        if (s.size() + line.size() > budget) break;
        s += line;
    }
    return s + QStringLiteral("[Fin des données]\n");
}

Input currentInput()
{
    {
        std::lock_guard<std::mutex> l(gInputMutex);
        if (gHasInput) return gInput;
    }
    Input in;
    if (datatable::hasCurrent()) {
        const datatable::Table& t = datatable::current();
        in.title = t.title();
        in.headers = t.headers;
        in.rows = t.cells;
    }
    return in;
}

Input inputFromGrid(const QVector<QStringList>& grid, const QString& title)
{
    Input in;
    in.title = title;
    if (grid.isEmpty()) return in;
    in.headers = grid.first();
    for (int i = 1; i < grid.size(); ++i)                  // lignes entièrement vides ignorées
        if (std::any_of(grid[i].cbegin(), grid[i].cend(), [](const QString& c) { return !c.trimmed().isEmpty(); })) in.rows << grid[i];
    return in;
}

Output run(const QString& code, const Input* inPtr, int timeoutMs)
{
    Output out;
    QElapsedTimer timer;
    timer.start();
    const Input in = inPtr ? *inPtr : currentInput();

    Api api;                                   // détruit après le moteur
    QJSEngine engine;                          // aucune extension : ni console, ni fichiers, ni réseau
    api.engine = &engine;
    api.out = &out;
    QJSEngine::setObjectOwnership(&api, QJSEngine::CppOwnership);
    QJSValue g = engine.globalObject();
    g.setProperty(QStringLiteral("seldon"), engine.newQObject(&api));
    if (in.isValid()) {
        g.setProperty(QStringLiteral("__data"), QString::fromUtf8(QJsonDocument(tableJson(in)).toJson(QJsonDocument::Compact)));
        g.setProperty(QStringLiteral("table"), engine.evaluate(QStringLiteral("JSON.parse(__data)")));
        g.deleteProperty(QStringLiteral("__data"));
    } else {
        g.setProperty(QStringLiteral("table"), QJSValue(QJSValue::NullValue));
    }
    const QJSValue pre = engine.evaluate(QString::fromLatin1(kPrelude));
    if (pre.isError()) { out.error = QStringLiteral("initialisation : %1").arg(pre.toString()); return out; }

    // Délai maximal : le moteur est interrompu depuis un autre fil (setInterrupted est sûr entre fils).
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::thread watchdog([&] {
        std::unique_lock<std::mutex> l(m);
        if (!cv.wait_for(l, std::chrono::milliseconds(std::max(100, timeoutMs)), [&] { return done; }))
            engine.setInterrupted(true);
    });
    const QJSValue r = engine.evaluate(code, QStringLiteral("programme"), 1);
    {
        std::lock_guard<std::mutex> l(m);
        done = true;
    }
    cv.notify_all();
    watchdog.join();

    out.ms = int(timer.elapsed());
    if (engine.isInterrupted()) {
        out.error = QStringLiteral("programme interrompu : délai maximal de %1 s dépassé (boucle sans fin ?)").arg(timeoutMs / 1000.0, 0, 'g', 3);
        return out;
    }
    if (r.isError()) {
        const int line = r.property(QStringLiteral("lineNumber")).toInt();
        out.error = line > 0 ? QStringLiteral("%1 (ligne %2)").arg(r.toString()).arg(line) : r.toString();
        return out;
    }
    // Valeur de la dernière instruction, si rien n'a été affiché (« table.rows.length »).
    if (out.text.isEmpty() && out.tables.isEmpty() && out.plots.isEmpty() && !r.isUndefined() && !r.isNull()) {
        const QJSValue j = engine.evaluate(QStringLiteral("(function(v){ return typeof v === 'object' ? JSON.stringify(v) : String(v); })")).call({ r });
        out.text = j.toString() + QLatin1Char('\n');
    }
    out.ok = true;
    return out;
}

RunOutcome outcome(const QJsonObject& request, DateFormat /*fmt*/)
{
    RunOutcome o;
    o.found = true;
    o.count = 1;
    o.requests << request;
    const bool isR = request.value("method").toString() == QLatin1String("r");
    const QString lang = isR ? QStringLiteral("R") : QStringLiteral("JavaScript");
    o.title = isR ? QStringLiteral("Programme R exécuté par SeldonH") : QStringLiteral("Traitement des données par SeldonH");
    const QString code = request.value("code").toString();
    const Input in = currentInput();
    QString html = MethodRunner::cardMarker(o.title);
    QString p = QStringLiteral("[Résultat du programme %1 exécuté par SeldonH — valeurs exactes, DÉJÀ AFFICHÉES à l'utilisateur dans une "
                               "fiche (texte, tableaux avec export CSV, figures) : ne les recalcule pas, ne les recopie pas (ni liste, ni "
                               "tableau) ; cite seulement une valeur dont ta réponse a besoin, à l'identique]\n").arg(lang);
    // Résultat commun aux deux langages.
    bool ok = false;
    QString text, warnings;
    QVector<Grid> tables;
    QVector<rscript::Figure> figures;
    bool truncated = false;
    int ms = 0;
    int jsPlots = 0;
    if (code.trimmed().isEmpty()) {
        o.error = QStringLiteral("programme absent : clé « code »");
    } else if (isR) {
        if (!rscript::confirm(code)) {
            o.error = QStringLiteral("exécution du programme R refusée par l'utilisateur (ne le relance pas sans qu'il le demande)");
        } else {
            const rscript::Output r = rscript::run(code, &in);
            ok = r.ok; text = r.text; warnings = r.warnings; tables = r.tables; figures = r.figures; truncated = r.truncated; ms = r.ms;
            if (!r.ok) o.error = r.error;
        }
    } else {
        const Output r = run(code, &in);
        ok = r.ok; text = r.text; tables = r.tables; truncated = r.truncated; ms = r.ms;
        o.extraPlots += r.plots;         // seldon.hist, courbe, nuage, boxplot : dans le panneau de graphiques
        jsPlots = int(r.plots.size());
        if (!r.ok) o.error = r.error;
    }
    // Ce qui a été produit est montré, même après une erreur R (sorties avant l'erreur).
    if (!text.trimmed().isEmpty()) {
        html += QStringLiteral("<pre>%1</pre>").arg(text.trimmed().toHtmlEscaped());
        p += text.left(kPromptBudget);
        if (text.size() > kPromptBudget) p += QStringLiteral("… (texte tronqué)\n");
    }
    int budget = kPromptBudget;
    for (int i = 0; i < tables.size(); ++i) {
        const Grid& g = tables[i];
        html += gridHtml(g, kShownRows);
        html += csvLink(g, tables.size() > 1 ? QStringLiteral("💾 Enregistrer le tableau %1 en CSV…").arg(i + 1)
                                             : QStringLiteral("💾 Enregistrer ce tableau en CSV…"));
        bool cut = false;
        const QString t = gridText(g, std::max(800, budget), &cut);
        budget -= t.size();
        p += QStringLiteral("Tableau%1 (%2 ligne(s), colonnes : %3) :\n%4")
                 .arg(tables.size() > 1 ? QStringLiteral(" %1").arg(i + 1) : QString())
                 .arg(g.rows.size()).arg(g.headers.join(QStringLiteral(", ")), t);
    }
    // Figures (R) : chacune dans son onglet du panneau de droite, avec une vignette dans le dialogue.
    for (int i = 0; i < figures.size(); ++i) {
        const QString title = figures.size() > 1 ? QStringLiteral("Figure R %1").arg(i + 1) : QStringLiteral("Figure R");
        o.extraPlots << QJsonObject{ { "title", title },
                                     { "image", QJsonObject{ { "format", figures[i].svg ? "svg" : "png" },
                                                             { "data", QString::fromLatin1(figures[i].data.toBase64()) } } } };
    }
    if (!figures.isEmpty()) {
        html += QStringLiteral("<p>📈 %1 figure(s), affichée(s) dans le panneau de graphiques (vignette%2 ci-dessous).</p>")
                    .arg(figures.size()).arg(figures.size() > 1 ? QStringLiteral("s") : QString());
        p += QStringLiteral("Figures produites : %1, affichées à l'utilisateur (tu ne les vois pas : ne les décris pas).\n").arg(figures.size());
    }
    if (jsPlots > 0) {
        html += QStringLiteral("<p>📈 %1 graphique(s), affiché(s) dans le panneau de graphiques.</p>").arg(jsPlots);
        p += QStringLiteral("Graphiques produits : %1, affichés à l'utilisateur dans le panneau de graphiques (tu ne les vois pas : "
                            "ne les décris pas, ne les retrace pas).\n").arg(jsPlots);
    }
    if (ok && text.trimmed().isEmpty() && tables.isEmpty() && figures.isEmpty() && jsPlots == 0) {
        html += QStringLiteral("<p><i>Le programme s'est exécuté sans rien afficher.</i></p>");
        p += isR ? QStringLiteral("(le programme n'a rien affiché : il faut cat(), print(), seldon_show() ou un graphique)\n")
                 : QStringLiteral("(le programme n'a rien affiché : il faut print(), show() ou un graphique seldon.hist…)\n");
    }
    if (!warnings.trimmed().isEmpty()) {
        html += QStringLiteral("<p><small>Messages de R :</small></p><pre><small>%1</small></pre>").arg(warnings.trimmed().toHtmlEscaped());
        p += QStringLiteral("Messages de R : %1\n").arg(warnings.trimmed().left(1000));
    }
    if (truncated) html += QStringLiteral("<p><small>Résultat tronqué (taille maximale atteinte).</small></p>");
    if (ok)
        html += QStringLiteral("<p><small>Valeurs calculées par SeldonH en exécutant le programme %1%2 (%3 ms).</small></p>")
                    .arg(lang, in.isValid() ? QStringLiteral(" sur « %1 » (%2 ligne(s))").arg(in.title.toHtmlEscaped()).arg(in.rows.size())
                                            : QString())
                    .arg(ms);
    if (!o.error.isEmpty()) {
        html += QStringLiteral("<p><b>⚠ Le programme n'a pas pu s'exécuter</b> : %1</p>").arg(o.error.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>")));
        p += QStringLiteral("Erreur : %1. %2Corrige le programme et redemande-le, ou explique le problème à l'utilisateur ; "
                            "n'invente aucun résultat.\n")
                 .arg(o.error, in.isValid() ? QString() : (isR ? QStringLiteral("Aucun tableau n'a été donné : « table » vaut NULL. ")
                                                               : QStringLiteral("Aucun tableau n'a été donné : « table » vaut null. ")));
    }
    html += codeMarker(code, isR ? QStringLiteral("r") : QStringLiteral("javascript"));
    o.noticeHtml = html;
    o.promptBlock = p;
    return o;
}

QString codeMarker(const QString& code, const QString& lang)
{
    const QByteArray b64 = code.trimmed().toUtf8().toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    // Langage avant le code (« r: ») ; sans préfixe : JavaScript (fiches du 30/11/2026 au matin).
    const QString l = lang.isEmpty() || lang == QLatin1String("javascript") ? QString() : lang + QLatin1Char(':');
    return QStringLiteral("<!--seldon-code:%1%2-->").arg(l, QString::fromLatin1(b64));
}

static const QRegularExpression& codeMarkerRe()
{
    static const QRegularExpression re(QStringLiteral("<!--seldon-code:(?:([a-z]+):)?([A-Za-z0-9_-]*)-->"));
    return re;
}

QStringList codesIn(const QString& html)
{
    QStringList out;
    for (auto it = codeMarkerRe().globalMatch(html); it.hasNext();)
        out << QString::fromUtf8(QByteArray::fromBase64(it.next().captured(2).toLatin1(),
                                                        QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
    return out;
}

QStringList codeLanguagesIn(const QString& html)
{
    QStringList out;
    for (auto it = codeMarkerRe().globalMatch(html); it.hasNext();) {
        const QString l = it.next().captured(1);
        out << (l.isEmpty() ? QStringLiteral("javascript") : l);
    }
    return out;
}

QString codeBlockHtml(const QString& code)
{
    QString esc = code.trimmed().toHtmlEscaped();
    // Fond porté par la case (bgcolor de <td>, comme le bandeau des fiches) : le texte de Qt ignore bgcolor sur <table>.
    return QStringLiteral("<table width=\"100%\" cellspacing=\"0\" cellpadding=\"8\" style=\"margin-top:4px\">"
                          "<tr><td bgcolor=\"#1e1e1e\" style=\"background-color:#1e1e1e\"><pre style=\"margin:0; white-space:pre-wrap; font-family:'Menlo','Consolas','DejaVu Sans Mono',monospace; font-size:small\">"
                          "<span style=\"color:#f0f0f0\">%1</span></pre></td></tr></table>").arg(esc);
}

QString scriptQuestion(const QString& code, const QString& lang)
{
    return QStringLiteral("```%1\n%2\n```").arg(lang == QLatin1String("r") ? QStringLiteral("r") : QStringLiteral("javascript"),
                                                  code.trimmed());
}

QVector<QJsonObject> scriptsInQuestion(const QString& question)
{
    QVector<QJsonObject> out;
    static const QRegularExpression re(QStringLiteral("^[ \\t]*```[ \\t]*(javascript|js|script|r)[ \\t]*\\n(.*?)^[ \\t]*```"),
                                       QRegularExpression::DotMatchesEverythingOption | QRegularExpression::MultilineOption
                                           | QRegularExpression::CaseInsensitiveOption);
    for (auto it = re.globalMatch(question); it.hasNext();) {
        const auto m = it.next();
        const QString code = m.captured(2);
        const bool isR = m.captured(1).compare(QLatin1String("r"), Qt::CaseInsensitive) == 0;
        if (!code.trimmed().isEmpty()) out << QJsonObject{ { "method", isR ? "r" : "script" }, { "code", code } };
    }
    return out;
}

void install()
{
    MethodRunner::setScriptHandler([](const QJsonObject& r, DateFormat f) { return outcome(r, f); });
}

bool asksLayout(const QString& question)
{
    const QString q = text::fold(question);
    static const QRegularExpression re(QStringLiteral(
        R"(\b(?:met(?:s|tre|tez|tons)?\s+en\s+forme|mise\s+en\s+forme|reformate[rz]?|formate[rz]?|presente[rz]?\s+(?:ce|le|mon|les|ces)\s+(?:tableau|donnees)|affiche[rz]?\s+(?:ce|le|mon)\s+tableau|(?:format|tidy|lay\s*out|display|show)\s+(?:this|the|my)\s+table)\b)"));
    return re.match(q).hasMatch();
}

QString layoutHtml(const Input& in, int maxRows)
{
    Grid g{ in.headers, in.rows };
    // Colonnes vides partout : masquées (gardées dans l'export CSV).
    QVector<bool> hide(g.headers.size(), false);
    QStringList hidden;
    for (int i = 0; i < g.headers.size(); ++i) {
        bool empty = true;
        for (const QStringList& r : g.rows)
            if (i < r.size() && !cellValue(r[i]).isNull()) { empty = false; break; }
        if (empty && !g.rows.isEmpty()) { hide[i] = true; hidden << (g.headers[i].trimmed().isEmpty() ? QStringLiteral("col_%1").arg(i + 1) : g.headers[i].trimmed()); }
    }
    QString h = MethodRunner::cardMarker(QStringLiteral("Tableau mis en forme par SeldonH"));
    h += QStringLiteral("<p><b>%1</b> — %2 ligne(s), %3 colonne(s)</p>")
             .arg(in.title.toHtmlEscaped()).arg(g.rows.size()).arg(g.headers.size());
    h += gridHtml(g, maxRows, hide);
    if (!hidden.isEmpty())
        h += QStringLiteral("<p><small>Colonnes sans valeur, masquées (gardées dans l'export) : %1.</small></p>").arg(hidden.join(QStringLiteral(", ")).toHtmlEscaped());
    h += csvLink(g, QStringLiteral("💾 Enregistrer ce tableau en CSV…"));
    return h;
}

} // namespace script
} // namespace seldon

#include "ScriptRunner.moc"
