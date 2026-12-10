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

#include "Calculator.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>
#include <vector>

#include "../methods/common/DateFormat.h"
#include "../methods/common/FuzzyWords.h"
#include "../methods/common/RefCurve.h"

namespace seldon {

namespace {

constexpr double kDeg = 3.14159265358979323846 / 180.0;
// Site de référence par défaut des réductions archéomagnétiques (Philippe, 08/12/2026) : Paris, comme les courbes par
// défaut (GAL2002sph2014 pour I et D, EurW_2017 pour F). Latitude Nord, longitude Est, en degrés décimaux.
constexpr double kParisLat = 48.856614;
constexpr double kParisLon = 2.3522219;
constexpr double kEarthR = 6.3712e6;          // rayon terrestre de référence (m)

// Angle écrit en degrés, minutes, secondes (16/11/2026, prompt réel « convertie de degres decimal W 00° 05' 52'' »,
// parti au modèle de langage sans outil) : « 48° 06′ 51″ N », « W 00° 05' 52'' », « 1°30' E », « 12,5° S » → dms(d;m;s),
// avec un signe -1 pour le sud et l'ouest (S, W, O) en 4e argument : « W 00° 05′ » garde son signe, ce que dms(-0;5)
// ne pourrait pas faire. Un « - » écrit devant l'angle reste l'opérateur moins.
QString angleNotation(const QString& text)
{
    if (!text.contains(QChar(0x00B0))) return text;
    static const QString N = QStringLiteral(R"((\d+(?:[.,]\d+)?))");
    static const QRegularExpression re(
        QStringLiteral(R"((?:(?<![A-Za-z0-9_])([NSEWO])\s*)?(?<![0-9_.,]))") + N
            + QStringLiteral(R"(\s*°\s*(?:)") + N + QStringLiteral(R"(\s*(?:′|'(?!')|’(?!’)|min\b)\s*)?(?:)") + N
            + QStringLiteral(R"(\s*(?:″|''|’’|"|sec\b)\s*)?(?:([NSEWO])(?![A-Za-z0-9_]))?)"),
        QRegularExpression::CaseInsensitiveOption);
    QString out;
    qsizetype last = 0;
    auto it = re.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        auto n = [&](int k) { QString v = m.captured(k); v.replace(QLatin1Char(','), QLatin1Char('.')); return v.isEmpty() ? QStringLiteral("0") : v; };
        const QString h = (m.captured(1) + m.captured(5)).toUpper();
        const bool neg = h.contains(QLatin1Char('S')) || h.contains(QLatin1Char('W')) || h.contains(QLatin1Char('O'));
        // Espace final rendu : « 45° 30' + 1 » garde son opérateur.
        const QString tailSpace = m.captured(0).endsWith(QLatin1Char(' ')) ? QStringLiteral(" ") : QString();
        out += text.mid(last, m.capturedStart() - last)
               + QStringLiteral("dms(%1;%2;%3;%4)").arg(n(2), n(3), n(4), neg ? QStringLiteral("-1") : QStringLiteral("1")) + tailSpace;
        last = m.capturedEnd();
    }
    out += text.mid(last);
    return out;
}

// Longitude ramenée dans ]-180 ; 180].
double wrap180(double a)
{
    a = std::fmod(a, 360.0);
    if (a <= -180.0) a += 360.0;
    if (a > 180.0) a -= 360.0;
    return a;
}

// Moment dipolaire (10²² A·m²) d'un champ F (µT) à la latitude (géographique pour le VADM, magnétique pour le VDM) :
// m = 4π R³ F / (µ0 √(1 + 3 sin² λ)).
double dipoleMoment(double fMicroT, double latDeg)
{
    const double s = std::sin(latDeg * kDeg);
    return 4.0 * M_PI * std::pow(kEarthR, 3) * fMicroT * 1e-6 / (4.0 * M_PI * 1e-7 * std::sqrt(1.0 + 3.0 * s * s)) / 1e22;
}

double roundTo(double v, int decimals) { const double k = std::pow(10.0, decimals); return std::round(v * k) / k; }

// Fonction gamma incomplète régularisée supérieure Q(a, x) (Numerical Recipes : série ou fraction continue).
double gammaQ(double a, double x)
{
    if (x <= 0) return 1.0;
    const double gln = std::lgamma(a);
    if (x < a + 1) {
        double ap = a, sum = 1.0 / a, del = sum;
        for (int n = 0; n < 500; ++n) { ap += 1; del *= x / ap; sum += del; if (std::abs(del) < std::abs(sum) * 1e-15) break; }
        return 1.0 - sum * std::exp(-x + a * std::log(x) - gln);
    }
    double b = x + 1 - a, c = 1e300, d = 1.0 / b, h = d;
    for (int i = 1; i < 500; ++i) {
        const double an = -i * (i - a);
        b += 2;
        d = an * d + b; if (std::abs(d) < 1e-300) d = 1e-300;
        c = b + an / c; if (std::abs(c) < 1e-300) c = 1e-300;
        d = 1.0 / d;
        const double del = d * c;
        h *= del;
        if (std::abs(del - 1.0) < 1e-15) break;
    }
    return std::exp(-x + a * std::log(x) - gln) * h;
}

// P(χ²_df > T) et quantile du χ² (bissection).
double chi2Upper(double T, int df) { return gammaQ(df / 2.0, T / 2.0); }
double chi2Quantile(double prob, int df)
{
    double lo = 0.0, hi = std::max(10.0, 10.0 * df);
    while (chi2Upper(hi, df) > 1 - prob) hi *= 2;
    for (int i = 0; i < 200; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (1.0 - chi2Upper(mid, df) < prob) lo = mid; else hi = mid;
    }
    return 0.5 * (lo + hi);
}

double gadInclination(double latDeg) { return std::atan(2.0 * std::tan(latDeg * kDeg)) / kDeg; }

// Direction (D, I) en un site à partir d'un pôle (lat, lon), en degrés.
void poleToDirection(double latP, double lonP, double latS, double lonS, double& D, double& I)
{
    const double lp = latP * kDeg, ls = latS * kDeg, dl = (lonP - lonS) * kDeg;
    const double cp = std::sin(ls) * std::sin(lp) + std::cos(ls) * std::cos(lp) * std::cos(dl);
    const double p = std::acos(std::clamp(cp, -1.0, 1.0));
    I = std::atan2(2.0 * std::cos(p), std::sin(p)) / kDeg;
    const double sd = std::cos(lp) * std::sin(dl) / std::sin(p);
    const double cd = (std::sin(lp) - std::sin(ls) * std::cos(p)) / (std::cos(ls) * std::sin(p));
    D = wrap180(std::atan2(sd, cd) / kDeg);
}

// Pôle géomagnétique virtuel d'une direction (D, I) mesurée au site (lat, lon) ; p = distance polaire (degrés).
void directionToPole(double latS, double lonS, double D, double I, double& latP, double& lonP, double& p)
{
    const double ls = latS * kDeg, d = D * kDeg, i = I * kDeg;
    const double pr = std::atan2(2.0, std::tan(i));                       // cot p = tan I / 2
    const double lp = std::asin(std::clamp(std::sin(ls) * std::cos(pr) + std::cos(ls) * std::sin(pr) * std::cos(d), -1.0, 1.0));
    const double beta = std::asin(std::clamp(std::sin(pr) * std::sin(d) / std::cos(lp), -1.0, 1.0)) / kDeg;
    lonP = std::cos(pr) >= std::sin(ls) * std::sin(lp) ? lonS + beta : lonS + 180.0 - beta;
    lonP = wrap180(lonP);
    latP = lp / kDeg;
    p = pr / kDeg;
}

bool isIdentStart(QChar c) { return c.isLetter() || c == QLatin1Char('_'); }
bool isIdentChar(QChar c)  { return c.isLetterOrNumber() || c == QLatin1Char('_'); }

const QStringList& reservedNames()
{
    static const QStringList r = Calculator::functionNames() + QStringList{ "pi", "e", "ans" };
    return r;
}


// ---------------------------------------------------------------- tableaux (30/11/2026)

using CValue = Calculator::Value;

CValue makeMat(int r, int c, QVector<double> d)
{
    CValue v;
    v.rows = r;
    v.cols = c;
    v.m = std::move(d);
    v.v = v.m.isEmpty() ? 0.0 : v.m.first();
    return v;
}

QString dimText(const CValue& a) { return QStringLiteral("%1×%2").arg(a.rows).arg(a.cols); }

// Décomposition LU avec pivot partiel (Doolittle, en place). Faux si la matrice est singulière.
bool luDecompose(QVector<double>& a, int n, QVector<int>& perm, int& sign)
{
    perm.resize(n);
    for (int i = 0; i < n; ++i) perm[i] = i;
    sign = 1;
    double scale = 0;
    for (double x : a) scale = std::max(scale, std::abs(x));
    const double tiny = (scale > 0 ? scale : 1.0) * 1e-13;
    for (int k = 0; k < n; ++k) {
        int p = k;
        for (int i = k + 1; i < n; ++i) if (std::abs(a[i * n + k]) > std::abs(a[p * n + k])) p = i;
        if (std::abs(a[p * n + k]) <= tiny) return false;
        if (p != k) {
            for (int j = 0; j < n; ++j) std::swap(a[k * n + j], a[p * n + j]);
            std::swap(perm[k], perm[p]);
            sign = -sign;
        }
        for (int i = k + 1; i < n; ++i) {
            a[i * n + k] /= a[k * n + k];
            for (int j = k + 1; j < n; ++j) a[i * n + j] -= a[i * n + k] * a[k * n + j];
        }
    }
    return true;
}

// Résout L U x = P b.
QVector<double> luSolve(const QVector<double>& lu, int n, const QVector<int>& perm, const QVector<double>& b)
{
    QVector<double> x(n);
    for (int i = 0; i < n; ++i) {
        double s = b[perm[i]];
        for (int j = 0; j < i; ++j) s -= lu[i * n + j] * x[j];
        x[i] = s;
    }
    for (int i = n - 1; i >= 0; --i) {
        double s = x[i];
        for (int j = i + 1; j < n; ++j) s -= lu[i * n + j] * x[j];
        x[i] = s / lu[i * n + i];
    }
    return x;
}

double determinant(const QVector<double>& a, int n)
{
    QVector<double> lu = a;
    QVector<int> perm;
    int sign = 1;
    if (!luDecompose(lu, n, perm, sign)) return 0.0;
    double d = sign;
    for (int i = 0; i < n; ++i) d *= lu[i * n + i];
    return d;
}

bool inverse(const QVector<double>& a, int n, QVector<double>& inv)
{
    QVector<double> lu = a;
    QVector<int> perm;
    int sign = 1;
    if (!luDecompose(lu, n, perm, sign)) return false;
    inv = QVector<double>(n * n);
    for (int j = 0; j < n; ++j) {
        QVector<double> e(n, 0.0);
        e[j] = 1.0;
        const QVector<double> col = luSolve(lu, n, perm, e);
        for (int i = 0; i < n; ++i) inv[i * n + j] = col[i];
    }
    return true;
}

bool symmetric(const QVector<double>& a, int n)
{
    double scale = 0;
    for (double x : a) scale = std::max(scale, std::abs(x));
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j)
            if (std::abs(a[i * n + j] - a[j * n + i]) > 1e-10 * std::max(scale, 1e-300)) return false;
    return true;
}

// Valeurs et vecteurs propres d'une matrice symétrique : méthode de Jacobi cyclique. vecs : vecteurs en colonnes.
void jacobiEigen(QVector<double> a, int n, QVector<double>& vals, QVector<double>& vecs)
{
    vecs = QVector<double>(n * n, 0.0);
    for (int i = 0; i < n; ++i) vecs[i * n + i] = 1.0;
    for (int sweep = 0; sweep < 100; ++sweep) {
        double off = 0;
        for (int i = 0; i < n; ++i) for (int j = i + 1; j < n; ++j) off += a[i * n + j] * a[i * n + j];
        if (off < 1e-30) break;
        for (int p = 0; p < n; ++p)
            for (int q = p + 1; q < n; ++q) {
                const double apq = a[p * n + q];
                if (std::abs(apq) < 1e-300) continue;
                const double theta = (a[q * n + q] - a[p * n + p]) / (2.0 * apq);
                const double t = (theta >= 0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
                const double c = 1.0 / std::sqrt(t * t + 1.0), sn = t * c;
                for (int k = 0; k < n; ++k) {                       // A ← Jᵀ A J
                    const double akp = a[k * n + p], akq = a[k * n + q];
                    a[k * n + p] = c * akp - sn * akq;
                    a[k * n + q] = sn * akp + c * akq;
                }
                for (int k = 0; k < n; ++k) {
                    const double apk = a[p * n + k], aqk = a[q * n + k];
                    a[p * n + k] = c * apk - sn * aqk;
                    a[q * n + k] = sn * apk + c * aqk;
                }
                for (int k = 0; k < n; ++k) {                       // V ← V J
                    const double vkp = vecs[k * n + p], vkq = vecs[k * n + q];
                    vecs[k * n + p] = c * vkp - sn * vkq;
                    vecs[k * n + q] = sn * vkp + c * vkq;
                }
            }
    }
    vals.resize(n);
    for (int i = 0; i < n; ++i) vals[i] = a[i * n + i];
}

// Valeurs propres d'une matrice quelconque : équilibrage, réduction de Hessenberg (élimination), puis algorithme QR à
// double décalage de Francis (« balanc », « elmhes », « hqr » de Numerical Recipes, indices 1..n). Faux si pas de
// convergence. wi ≠ 0 : paire de valeurs complexes conjuguées.
bool hqrEigen(const QVector<double>& in, int n, std::vector<double>& wr, std::vector<double>& wi)
{
    std::vector<std::vector<double>> a(n + 1, std::vector<double>(n + 1, 0.0));
    for (int i = 1; i <= n; ++i) for (int j = 1; j <= n; ++j) a[i][j] = in[(i - 1) * n + (j - 1)];
    // balanc
    {
        const double radix = 2.0, sqrdx = radix * radix;
        bool last = false;
        while (!last) {
            last = true;
            for (int i = 1; i <= n; ++i) {
                double r = 0, c = 0;
                for (int j = 1; j <= n; ++j) if (j != i) { c += std::abs(a[j][i]); r += std::abs(a[i][j]); }
                if (c != 0 && r != 0) {
                    double g = r / radix, f = 1.0;
                    const double sum = c + r;
                    while (c < g) { f *= radix; c *= sqrdx; }
                    g = r * radix;
                    while (c > g) { f /= radix; c /= sqrdx; }
                    if ((c + r) / f < 0.95 * sum) {
                        last = false;
                        g = 1.0 / f;
                        for (int j = 1; j <= n; ++j) a[i][j] *= g;
                        for (int j = 1; j <= n; ++j) a[j][i] *= f;
                    }
                }
            }
        }
    }
    // elmhes
    for (int m = 2; m < n; ++m) {
        double x = 0.0;
        int i = m;
        for (int j = m; j <= n; ++j) if (std::abs(a[j][m - 1]) > std::abs(x)) { x = a[j][m - 1]; i = j; }
        if (i != m) {
            for (int j = m - 1; j <= n; ++j) std::swap(a[i][j], a[m][j]);
            for (int j = 1; j <= n; ++j) std::swap(a[j][i], a[j][m]);
        }
        if (x != 0.0) {
            for (i = m + 1; i <= n; ++i) {
                double y = a[i][m - 1];
                if (y != 0.0) {
                    y /= x;
                    a[i][m - 1] = y;
                    for (int j = m; j <= n; ++j) a[i][j] -= y * a[m][j];
                    for (int j = 1; j <= n; ++j) a[j][m] += y * a[j][i];
                }
            }
        }
    }
    for (int i = 3; i <= n; ++i) for (int j = 1; j < i - 1; ++j) a[i][j] = 0.0;     // multiplicateurs effacés
    // hqr
    wr.assign(n + 1, 0.0);
    wi.assign(n + 1, 0.0);
    auto sign = [](double x, double y) { return y >= 0.0 ? std::abs(x) : -std::abs(x); };
    double anorm = 0.0;
    for (int i = 1; i <= n; ++i) for (int j = std::max(i - 1, 1); j <= n; ++j) anorm += std::abs(a[i][j]);
    int nn = n;
    double t = 0.0;
    double p = 0, q = 0, r = 0, s = 0, w = 0, x = 0, y = 0, z = 0;
    while (nn >= 1) {
        int its = 0, l;
        do {
            for (l = nn; l >= 2; --l) {
                s = std::abs(a[l - 1][l - 1]) + std::abs(a[l][l]);
                if (s == 0.0) s = anorm;
                if (std::abs(a[l][l - 1]) <= DBL_EPSILON * s) { a[l][l - 1] = 0.0; break; }
            }
            x = a[nn][nn];
            if (l == nn) {
                wr[nn] = x + t;
                wi[nn--] = 0.0;
            } else {
                y = a[nn - 1][nn - 1];
                w = a[nn][nn - 1] * a[nn - 1][nn];
                if (l == nn - 1) {
                    p = 0.5 * (y - x);
                    q = p * p + w;
                    z = std::sqrt(std::abs(q));
                    x += t;
                    if (q >= 0.0) {
                        z = p + sign(z, p);
                        wr[nn - 1] = wr[nn] = x + z;
                        if (z != 0.0) wr[nn] = x - w / z;
                        wi[nn - 1] = wi[nn] = 0.0;
                    } else {
                        wr[nn - 1] = wr[nn] = x + p;
                        wi[nn - 1] = -(wi[nn] = z);
                    }
                    nn -= 2;
                } else {
                    if (its == 60) return false;
                    if (its == 10 || its == 20 || its == 40) {
                        t += x;
                        for (int i = 1; i <= nn; ++i) a[i][i] -= x;
                        s = std::abs(a[nn][nn - 1]) + std::abs(a[nn - 1][nn - 2]);
                        y = x = 0.75 * s;
                        w = -0.4375 * s * s;
                    }
                    ++its;
                    int m;
                    for (m = nn - 2; m >= l; --m) {
                        z = a[m][m];
                        r = x - z;
                        s = y - z;
                        p = (r * s - w) / a[m + 1][m] + a[m][m + 1];
                        q = a[m + 1][m + 1] - z - r - s;
                        r = a[m + 2][m + 1];
                        s = std::abs(p) + std::abs(q) + std::abs(r);
                        p /= s;
                        q /= s;
                        r /= s;
                        if (m == l) break;
                        const double u = std::abs(a[m][m - 1]) * (std::abs(q) + std::abs(r));
                        const double v = std::abs(p) * (std::abs(a[m - 1][m - 1]) + std::abs(z) + std::abs(a[m + 1][m + 1]));
                        if (u <= DBL_EPSILON * v) break;
                    }
                    for (int i = m + 2; i <= nn; ++i) {
                        a[i][i - 2] = 0.0;
                        if (i != m + 2) a[i][i - 3] = 0.0;
                    }
                    for (int k = m; k <= nn - 1; ++k) {
                        if (k != m) {
                            p = a[k][k - 1];
                            q = a[k + 1][k - 1];
                            r = 0.0;
                            if (k != nn - 1) r = a[k + 2][k - 1];
                            if ((x = std::abs(p) + std::abs(q) + std::abs(r)) != 0.0) {
                                p /= x;
                                q /= x;
                                r /= x;
                            }
                        }
                        if ((s = sign(std::sqrt(p * p + q * q + r * r), p)) != 0.0) {
                            if (k == m) {
                                if (l != m) a[k][k - 1] = -a[k][k - 1];
                            } else {
                                a[k][k - 1] = -s * x;
                            }
                            p += s;
                            x = p / s;
                            y = q / s;
                            z = r / s;
                            q /= p;
                            r /= p;
                            for (int j = k; j <= nn; ++j) {
                                p = a[k][j] + q * a[k + 1][j];
                                if (k != nn - 1) {
                                    p += r * a[k + 2][j];
                                    a[k + 2][j] -= p * z;
                                }
                                a[k + 1][j] -= p * y;
                                a[k][j] -= p * x;
                            }
                            const int mmin = nn < k + 3 ? nn : k + 3;
                            for (int i = l; i <= mmin; ++i) {
                                p = x * a[i][k] + y * a[i][k + 1];
                                if (k != nn - 1) {
                                    p += z * a[i][k + 2];
                                    a[i][k + 2] -= p * r;
                                }
                                a[i][k + 1] -= p * q;
                                a[i][k] -= p;
                            }
                        }
                    }
                }
            }
        } while (l < nn - 1);
    }
    wr.erase(wr.begin());
    wi.erase(wi.begin());
    return true;
}

// Vecteur propre d'une valeur propre réelle λ : itération inverse sur (A − μ I), μ = λ légèrement décalée ; norme 1.
QVector<double> inverseIteration(const QVector<double>& A, int n, double lambda)
{
    double scale = 0;
    for (double x : A) scale = std::max(scale, std::abs(x));
    const double mu = lambda + 1e-10 * std::max(1.0, std::max(scale, std::abs(lambda)));
    QVector<double> lu = A;
    for (int i = 0; i < n; ++i) lu[i * n + i] -= mu;
    QVector<int> perm;
    int sign = 1;
    if (!luDecompose(lu, n, perm, sign)) {                 // exactement singulière : petit décalage supplémentaire
        lu = A;
        for (int i = 0; i < n; ++i) lu[i * n + i] -= mu + 1e-8 * std::max(1.0, scale);
        if (!luDecompose(lu, n, perm, sign)) return {};
    }
    QVector<double> v(n);
    for (int i = 0; i < n; ++i) v[i] = 1.0 / std::sqrt(double(n)) + 0.01 * (i + 1);
    for (int it = 0; it < 8; ++it) {
        v = luSolve(lu, n, perm, v);
        double norm = 0;
        for (double x : v) norm += x * x;
        norm = std::sqrt(norm);
        if (!(norm > 0) || !std::isfinite(norm)) return {};
        for (double& x : v) x /= norm;
    }
    return v;
}

// Signe d'un vecteur propre : composante de plus grande valeur absolue positive (résultat reproductible).
void normalizeSign(QVector<double>& vecs, int n, int col)
{
    int best = 0;
    for (int i = 1; i < n; ++i) if (std::abs(vecs[i * n + col]) > std::abs(vecs[best * n + col]) + 1e-12) best = i;
    if (vecs[best * n + col] < 0) for (int i = 0; i < n; ++i) vecs[i * n + col] = -vecs[i * n + col];
}

// Quantile de type 7 (défaut de R et de numpy) d'une liste triée.
double quantile7(const QVector<double>& x, double p)
{
    if (x.isEmpty()) return std::nan("");
    const double h = (x.size() - 1) * p;
    const int lo = int(std::floor(h));
    if (lo + 1 >= x.size()) return x.last();
    return x[lo] + (h - lo) * (x[lo + 1] - x[lo]);
}

QJsonArray jsonArray(const QVector<double>& v)
{
    QJsonArray a;
    for (double x : v) a.append(x);
    return a;
}

// Nom d'un argument pour les axes et la légende : le nom de la variable s'il est simple, sinon `fallback`.
QString argLabel(const QStringList& texts, int i, const QString& fallback)
{
    static const QRegularExpression ident(QStringLiteral(R"(^[A-Za-z_][A-Za-z0-9_]*$)"));
    const QString t = texts.value(i).trimmed();
    return ident.match(t).hasMatch() ? t : fallback;
}

} // namespace

QStringList Calculator::functionNames()
{
    return { "sqrt", "racine", "exp", "ln", "log", "log10", "abs", "round", "arrondi", "floor", "ceil", "min", "max",
             "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinr", "cosr", "tanr", "rad", "deg",
             "adtobp", "bptoad", "adtob2k", "b2ktoad", "bptob2k", "b2ktobp", "adtoka", "katoad", "adtoma", "matoad",
             "adtobc", "bctoad", "c14tof14c", "f14ctoc14", "vgp", "vgptodi", "reducvgp", "igad", "reducgad",
             "vadm", "vdm", "vadmtof", "reducvadm", "val", "err", "somme", "sum", "moyenne", "mean", "ecart_type", "écart_type",
             "sd", "mediane", "médiane", "median", "moy_ponderee", "moy_pondérée", "wmean", "dms", "ddtodms",
             // tableaux et graphiques (30/11/2026)
             "transpose", "transposee", "transposée", "inv", "inverse", "det", "determinant", "déterminant", "trace", "identite",
             "identité", "eye", "zeros", "diag", "seq", "sequence", "séquence", "longueur", "length", "taille", "elt", "element",
             "élément", "ligne", "colonne", "produit_matrices", "matmul", "somme_matrices", "matadd", "valeurs_propres",
             "eigenvalues", "eigval", "vecteurs_propres", "eigenvectors", "eigvec", "hist", "histogramme", "courbe", "curve",
             "nuage", "scatter", "boxplot", "boite", "boîte" };
}

// Analyseur à descente récursive. Une erreur de syntaxe (ou un nom inconnu) dit que le texte n'est pas un calcul ;
// une erreur mathématique (division par zéro, racine d'un négatif) est un calcul dont le résultat est une erreur.
struct Calculator::Eval {
    QString s;
    int pos = 0;
    // Dans les parenthèses d'un appel de fonction, la virgule sépare les arguments… sauf si ceux-ci sont séparés par
    // « ; » : elle est alors décimale (moyenne(15,6; 12) = moyenne de 15,6 et 12 ; max(1,5) = max de 1 et 5).
    bool commaSeparates = false;

    // Les arguments de l'appel qui commence en `from` (juste après « ( ») contiennent-ils un « ; » à leur niveau ?
    bool semicolonArgs(int from) const
    {
        int depth = 0;
        for (int k = from; k < s.size(); ++k) {
            const QChar c = s[k];
            if (c == QLatin1Char('(') || c == QLatin1Char('[')) ++depth;
            else if (c == QLatin1Char(')') || c == QLatin1Char(']')) { if (depth == 0) return false; --depth; }
            else if (c == QLatin1Char(';') && depth == 0) return true;
        }
        return false;
    }
    const QHash<QString, Value>& vars;
    Value ans;
    bool hasAns = false;
    QString err;
    bool syntax = false;
    QVector<QPair<QString, double>> parts;        // fonction à plusieurs résultats
    QString details;
    QJsonObject plot;                             // graphique demandé (hist, courbe, nuage, boxplot)
    // Directement dans des crochets (pas dans des parenthèses) : « [0 -1] » = deux éléments, 0 et −1 (règle de MATLAB :
    // signe précédé d'une espace et collé au nombre qui suit) ; « [0 - 1] » et « [0-1] » restent des soustractions.
    bool inBracket = false;
    bool signStartsElement() const
    {
        if (!inBracket || pos == 0 || pos + 1 >= s.size()) return false;
        const QChar c = s[pos];
        if (c != QLatin1Char('-') && c != QLatin1Char('+') && c != QChar(0x2212)) return false;
        return s[pos - 1].isSpace() && !s[pos + 1].isSpace();
    }
    QStringList argTexts;                         // texte des arguments de l'appel en cours (noms des axes)
    QStringList argNames;                         // nom des arguments nommés (« h = 2 ») de l'appel en cours, vide sinon

    // Argument nommé en `from` : « nom = » (pas « == »). Renvoie le nom et place `after` juste après « = ».
    QString namedArgAt(int from, int& after) const
    {
        int k = from;
        while (k < s.size() && s[k].isSpace()) ++k;
        if (k >= s.size() || !isIdentStart(s[k])) return QString();
        const int start = k;
        while (k < s.size() && isIdentChar(s[k])) ++k;
        const QString name = s.mid(start, k - start);
        while (k < s.size() && s[k].isSpace()) ++k;
        if (k >= s.size() || s[k] != QLatin1Char('=') || (k + 1 < s.size() && s[k + 1] == QLatin1Char('='))) return QString();
        after = k + 1;
        return name.toLower();
    }

    Eval(const QString& text, const QHash<QString, Value>& v, Value a, bool ha) : s(text), vars(v), ans(a), hasAns(ha) {}

    void skip() { while (pos < s.size() && s[pos].isSpace()) ++pos; }
    QChar peek() { skip(); return pos < s.size() ? s[pos] : QChar(); }
    QChar at(int i) const { return i < s.size() ? s[i] : QChar(); }
    bool eat(QChar c) { if (peek() == c) { ++pos; return true; } return false; }
    double fail(const QString& m, bool syn)
    {
        if (err.isEmpty()) { err = m; syntax = syn; }
        return std::numeric_limits<double>::quiet_NaN();
    }
    Value failV(const QString& m, bool syn) { Value r; r.v = fail(m, syn); return r; }   // e = 0, pas de matrice

    // « ± », « +- » ou « +/- » à la position courante (espaces permis) : longueur du signe, 0 sinon.
    int pmLength()
    {
        skip();
        if (at(pos) == QChar(0x00B1)) return 1;
        if (at(pos) != QLatin1Char('+')) return 0;
        int k = pos + 1;
        while (k < s.size() && s[k].isSpace()) ++k;
        if (at(k) == QLatin1Char('-')) return k + 1 - pos;
        if (at(k) == QLatin1Char('/')) {
            ++k;
            while (k < s.size() && s[k].isSpace()) ++k;
            if (at(k) == QLatin1Char('-')) return k + 1 - pos;
        }
        return 0;
    }

    // Propagation au premier ordre, erreurs supposées indépendantes : σ² = Σ (∂f/∂xᵢ · σᵢ)².
    Value expr()
    {
        Value v = term();
        for (;;) {
            if (!err.isEmpty()) return v;
            if (const int n = pmLength()) {                       // valeur ± erreur
                pos += n;
                const Value e = term();
                if (v.isMat() || e.isMat()) return failV(QStringLiteral("« ± » ne s'applique pas à un tableau"), false);
                v = Value{ v.v, std::hypot(v.e, std::abs(e.v)) };
            } else if ((peek(), signStartsElement())) {
                return v;                                         // [0 -1] : nouvel élément négatif
            } else if (eat(QLatin1Char('+'))) {
                const Value b = term();
                if (v.isMat() || b.isMat()) { v = matAddSub(v, b, 1.0); continue; }
                v = Value{ v.v + b.v, std::hypot(v.e, b.e) };
            } else if (eat(QLatin1Char('-')) || eat(QChar(0x2212))) {
                const Value b = term();
                if (v.isMat() || b.isMat()) { v = matAddSub(v, b, -1.0); continue; }
                v = Value{ v.v - b.v, std::hypot(v.e, b.e) };
            } else return v;
        }
    }

    Value term()
    {
        Value v = unary();
        for (;;) {
            if (!err.isEmpty()) return v;
            const QChar c = peek();
            if ((c == QLatin1Char('*') && at(pos + 1) != QLatin1Char('*')) || c == QChar(0x00D7) || c == QChar(0x00B7)) {
                ++pos;
                const Value b = unary();
                if (v.isMat() || b.isMat()) { v = matMul(v, b); continue; }
                v = Value{ v.v * b.v, std::hypot(b.v * v.e, v.v * b.e) };
            } else if (c == QLatin1Char('/') || c == QChar(0x00F7)) {
                ++pos;
                const Value d = unary();
                if (d.isMat()) return failV(QStringLiteral("division par un tableau : multipliez par son inverse, inv(…)"), false);
                if (d.v == 0.0 && err.isEmpty()) return failV(QStringLiteral("division par zéro"), false);
                if (v.isMat()) { for (double& x : v.m) x /= d.v; v.v = v.m.first(); continue; }
                v = Value{ v.v / d.v, std::hypot(v.e / d.v, v.v * d.e / (d.v * d.v)) };
            } else return v;
        }
    }

    Value unary()
    {
        if (eat(QLatin1Char('-')) || eat(QChar(0x2212))) {
            Value v = unary();
            if (v.isMat()) { for (double& x : v.m) x = -x; v.v = v.m.first(); return v; }
            return Value{ -v.v, v.e };
        }
        if (eat(QLatin1Char('+'))) return unary();
        return power();
    }

    Value power()
    {
        Value b = primary();
        if (!err.isEmpty()) return b;
        if (b.isMat()) {                                                     // A^n : produit matriciel (n = −1 : inverse)
            if (peek() == QChar(0x00B2)) { ++pos; return matMul(b, b); }
            if (peek() == QLatin1Char('^') || (peek() == QLatin1Char('*') && at(pos + 1) == QLatin1Char('*'))) {
                pos += s[pos] == QLatin1Char('^') ? 1 : 2;
                const Value e = unary();
                if (!err.isEmpty()) return e;
                return matPower(b, e);
            }
            return b;
        }
        if (eat(QChar(0x00B2))) b = Value{ b.v * b.v, std::abs(2.0 * b.v) * b.e };          // x²
        if (peek() == QLatin1Char('^') || (peek() == QLatin1Char('*') && at(pos + 1) == QLatin1Char('*'))) {
            pos += s[pos] == QLatin1Char('^') ? 1 : 2;
            const Value e = unary();                                        // associatif à droite : 2^3^2 = 2^9
            if (!err.isEmpty()) return e;
            if (e.isMat()) return failV(QStringLiteral("exposant tableau non défini"), false);
            const double r = std::pow(b.v, e.v);
            if (std::isnan(r)) return failV(QStringLiteral("puissance non définie (%1 ^ %2)").arg(format(b.v), format(e.v)), false);
            double sb = b.e > 0 ? e.v * std::pow(b.v, e.v - 1.0) * b.e : 0.0;
            double se = (e.e > 0 && b.v > 0) ? r * std::log(b.v) * e.e : 0.0;
            return Value{ r, std::hypot(sb, se) };
        }
        return b;
    }

    double number()
    {
        const int start = pos;
        while (pos < s.size() && s[pos].isDigit()) ++pos;
        const QChar c = at(pos);
        if ((c == QLatin1Char('.') || (c == QLatin1Char(',') && !commaSeparates)) && at(pos + 1).isDigit()) {
            ++pos;
            while (pos < s.size() && s[pos].isDigit()) ++pos;
        }
        if ((at(pos) == QLatin1Char('e') || at(pos) == QLatin1Char('E'))
            && (at(pos + 1).isDigit() || ((at(pos + 1) == QLatin1Char('+') || at(pos + 1) == QLatin1Char('-')) && at(pos + 2).isDigit()))) {
            pos += 2;
            while (pos < s.size() && s[pos].isDigit()) ++pos;
        }
        QString t = s.mid(start, pos - start);
        t.replace(QLatin1Char(','), QLatin1Char('.'));
        bool ok = false;
        const double v = t.toDouble(&ok);
        return ok ? v : fail(QStringLiteral("nombre illisible « %1 »").arg(t), true);
    }

    Value primary()
    {
        const QChar c = peek();
        if (c.isNull()) return failV(QStringLiteral("expression incomplète"), true);
        if (eat(QLatin1Char('('))) {
            const bool saved = commaSeparates;
            const bool savedIn = inBracket;
            commaSeparates = false;                                          // (1,5) : virgule décimale
            inBracket = false;
            const Value v = expr();
            commaSeparates = saved;
            inBracket = savedIn;
            if (!err.isEmpty()) return v;
            if (!eat(QLatin1Char(')'))) return failV(QStringLiteral("parenthèse fermante manquante"), true);
            return v;
        }
        if (eat(QLatin1Char('['))) return bracket();
        if (c.isDigit() || (c == QLatin1Char('.') && at(pos + 1).isDigit())) return Value{ number(), 0.0 };
        if (c == QChar(0x03C0)) { ++pos; return Value{ M_PI, 0.0 }; }       // π
        if (!isIdentStart(c)) return failV(QStringLiteral("caractère inattendu « %1 »").arg(c), true);
        const int start = pos;
        while (pos < s.size() && isIdentChar(s[pos])) ++pos;
        const QString name = s.mid(start, pos - start);
        const QString low = name.toLower();
        if (peek() == QLatin1Char('(')) {
            ++pos;
            const bool saved = commaSeparates;
            // Fonction à un seul argument : « racine(12,5) » = racine de 12,5 (virgule décimale, prompt réel du 16/11/2026).
            static const QStringList oneArg{ "sqrt", "racine", "exp", "ln", "log", "log10", "abs", "floor", "ceil", "sin", "cos", "tan",
                                             "asin", "acos", "atan", "sinr", "cosr", "tanr", "rad", "deg", "adtobp", "bptoad", "adtob2k",
                                             "b2ktoad", "bptob2k", "b2ktobp", "adtoka", "katoad", "adtoma", "matoad", "adtobc", "bctoad",
                                             "igad", "val", "err", "ddtodms" };
            commaSeparates = !semicolonArgs(pos) && !oneArg.contains(low);
            QVector<Value> args;
            QStringList texts, names;
            const bool savedIn = inBracket;
            inBracket = false;
            struct Restore { bool& r; bool v; ~Restore() { r = v; } } restoreIn{ inBracket, savedIn };
            if (!eat(QLatin1Char(')'))) {
                for (;;) {
                    int argStart = pos, after = pos;
                    const QString argName = namedArgAt(pos, after);   // hist(x; h = 1,5)
                    if (!argName.isEmpty()) pos = argStart = after;
                    names << argName;
                    args << expr();
                    texts << s.mid(argStart, pos - argStart).trimmed();
                    if (!err.isEmpty()) { commaSeparates = saved; return args.last(); }
                    if (eat(QLatin1Char(';')) || eat(QLatin1Char(','))) continue;     // « 15, 6 » (espace) : séparateur
                    if (eat(QLatin1Char(')'))) break;
                    commaSeparates = saved;
                    return failV(QStringLiteral("« ) » attendue après les arguments de %1").arg(name), true);
                }
            }
            commaSeparates = saved;
            argTexts = texts;
            argNames = names;
            static const QStringList acceptsNamed{ "hist", "histogramme" };
            if (!acceptsNamed.contains(low)) {
                for (const QString& n : names)
                    if (!n.isEmpty()) return failV(QStringLiteral("%1 n'accepte pas d'argument nommé (« %2 = »)").arg(name, n), true);
            }
            return callV(low, name, args);
        }
        if (low == QLatin1String("pi")) return Value{ M_PI, 0.0 };
        if (low == QLatin1String("e")) return Value{ M_E, 0.0 };
        if (low == QLatin1String("ans")) return hasAns ? ans : failV(QStringLiteral("aucun résultat précédent (ans)"), false);
        if (vars.contains(low)) return vars.value(low);
        return failV(QStringLiteral("nom inconnu « %1 »").arg(name), true);
    }

    // ------------------------------------------------------------ tableaux (30/11/2026)

    // A ± B (même taille), ou tableau ± nombre (chaque élément).
    Value matAddSub(const Value& a, const Value& b, double sign)
    {
        if (a.isMat() && b.isMat()) {
            if (a.rows != b.rows || a.cols != b.cols)
                return failV(QStringLiteral("tailles différentes : %1 et %2").arg(dimText(a), dimText(b)), false);
            Value r = a;
            for (int i = 0; i < r.m.size(); ++i) r.m[i] += sign * b.m[i];
            r.v = r.m.first();
            return r;
        }
        if (a.isMat()) { Value r = a; for (double& x : r.m) x += sign * b.v; r.v = r.m.first(); return r; }
        Value r = b;
        for (double& x : r.m) x = a.v + sign * x;
        r.v = r.m.first();
        return r;
    }

    // Produit matriciel ; nombre × tableau élément par élément. Une liste (1×n) est prise en colonne si le produit l'exige
    // (A * [1; 2] avec A 2×2) ; le résultat est alors une liste.
    Value matMul(const Value& a, const Value& b)
    {
        if (!a.isMat() || !b.isMat()) {
            const double k = a.isMat() ? b.v : a.v;
            Value r = a.isMat() ? a : b;
            for (double& x : r.m) x *= k;
            r.v = r.m.first();
            return r;
        }
        Value B = b;
        bool asColumn = false;
        if (a.cols != B.rows && B.rows == 1 && B.cols == a.cols) { B.rows = B.cols; B.cols = 1; asColumn = true; }
        if (a.cols != B.rows)
            return failV(QStringLiteral("produit impossible : %1 × %2 (le nombre de colonnes de la première doit être celui des "
                                        "lignes de la seconde)").arg(dimText(a), dimText(b)), false);
        QVector<double> m(a.rows * B.cols, 0.0);
        for (int i = 0; i < a.rows; ++i)
            for (int j = 0; j < B.cols; ++j) {
                double sum = 0;
                for (int k = 0; k < a.cols; ++k) sum += a.m[i * a.cols + k] * B.m[k * B.cols + j];
                m[i * B.cols + j] = sum;
            }
        if (asColumn) return makeMat(1, a.rows, m);
        return makeMat(a.rows, B.cols, m);
    }

    Value matPower(const Value& a, const Value& e)
    {
        if (e.isMat() || e.v != std::round(e.v)) return failV(QStringLiteral("puissance d'une matrice : exposant entier seulement"), false);
        if (a.rows != a.cols) return failV(QStringLiteral("puissance d'une matrice non carrée (%1)").arg(dimText(a)), false);
        const int n = a.rows;
        int k = int(e.v);
        Value base = a;
        if (k < 0) {
            QVector<double> inv;
            if (!inverse(a.m, n, inv)) return failV(QStringLiteral("matrice singulière (déterminant nul) : pas d'inverse"), false);
            base = makeMat(n, n, inv);
            k = -k;
        }
        QVector<double> id(n * n, 0.0);
        for (int i = 0; i < n; ++i) id[i * n + i] = 1.0;
        Value r = makeMat(n, n, id);
        for (int i = 0; i < k && err.isEmpty(); ++i) r = matMul(r, base);
        return r;
    }

    // « [ » déjà lu : liste ou matrice (voir l'en-tête). « , » sépare les éléments sauf si un « ; » est présent (décimale).
    Value bracket()
    {
        const bool saved = commaSeparates;
        commaSeparates = !semicolonArgs(pos);
        const bool savedIn = inBracket;
        inBracket = true;
        struct Restore { bool& r; bool v; ~Restore() { r = v; } } restoreIn{ inBracket, savedIn };
        QVector<QVector<Value>> rows(1);
        bool multi = false;                                  // un rang contient plusieurs éléments (espaces ou virgules)
        if (peek() == QLatin1Char(']')) { commaSeparates = saved; return failV(QStringLiteral("tableau vide []"), false); }
        for (;;) {
            const Value v = expr();
            if (!err.isEmpty()) { commaSeparates = saved; return v; }
            rows.last() << v;
            if (eat(QLatin1Char(']'))) break;
            if (eat(QLatin1Char(';'))) { rows.append(QVector<Value>()); continue; }
            if (eat(QLatin1Char(','))) { multi = true; continue; }
            const QChar c = peek();
            if (c.isDigit() || c == QLatin1Char('.') || isIdentStart(c) || c == QLatin1Char('(') || c == QLatin1Char('[')
                || c == QChar(0x03C0) || signStartsElement()) { multi = true; continue; }       // éléments séparés par des espaces
            commaSeparates = saved;
            return failV(c.isNull() ? QStringLiteral("« ] » manquant") : QStringLiteral("caractère inattendu « %1 » dans un tableau").arg(c), true);
        }
        commaSeparates = saved;
        for (const auto& r : rows) if (r.isEmpty()) return failV(QStringLiteral("élément vide dans un tableau"), true);
        // [1, 2, 3] (une ligne) ; [1; 2; 3] (liste) ; [[1; 2]; [3; 4]] (une liste par ligne) ; [1 2; 3 4].
        auto rowOf = [&](const QVector<Value>& r, QVector<double>& out) {
            for (const Value& v : r) {
                if (v.isMat() && v.rows != 1) { fail(QStringLiteral("un élément de tableau ne peut pas être une matrice"), false); return; }
                if (v.isMat()) out += v.m; else out << v.v;
            }
        };
        if (!multi && rows.size() > 1
            && std::all_of(rows.begin(), rows.end(), [](const QVector<Value>& r) { return !r.first().isMat(); })) {
            QVector<double> d;                               // [1; 2; 3] : liste
            for (const auto& r : rows) d << r.first().v;
            return makeMat(1, int(d.size()), d);
        }
        // [[1, 2], [3, 4]] (écriture de Python) : listes séparées par des virgules, une par ligne.
        if (rows.size() == 1 && rows[0].size() > 1
            && std::all_of(rows[0].begin(), rows[0].end(), [](const Value& v) { return v.isMat(); })) {
            QVector<QVector<Value>> split;
            for (const Value& v : rows[0]) split << QVector<Value>{ v };
            rows = split;
        }
        QVector<double> d;
        int cols = -1;
        for (const auto& r : rows) {
            QVector<double> line;
            rowOf(r, line);
            if (!err.isEmpty()) return Value{};
            if (cols >= 0 && line.size() != cols)
                return failV(QStringLiteral("lignes de longueurs différentes (%1 et %2)").arg(cols).arg(line.size()), false);
            cols = int(line.size());
            d += line;
        }
        return makeMat(int(rows.size()), cols, d);
    }

    // Tableau ou nombre → éléments.
    static QVector<double> elems(const Value& v) { return v.isMat() ? v.m : QVector<double>{ v.v }; }

    int intArg(const Value& v, const QString& shown, const QString& what)
    {
        if (v.isMat() || v.v != std::round(v.v)) { fail(QStringLiteral("%1 : %2 doit être un nombre entier").arg(shown, what), false); return 0; }
        return int(v.v);
    }

    // Fonctions de tableaux et graphiques ; vrai si `f` en est une (résultat dans r).
    bool tableCall(const QString& f, const QString& shown, const QVector<Value>& a, Value& r)
    {
        auto need = [&](int lo, int hi) {
            if (a.size() >= lo && a.size() <= hi) return true;
            fail(lo == hi ? QStringLiteral("%1 attend %2 argument%3").arg(shown).arg(lo).arg(lo > 1 ? "s" : "")
                          : QStringLiteral("%1 attend de %2 à %3 arguments").arg(shown).arg(lo).arg(hi), true);
            r = Value{};
            return false;
        };
        auto square = [&](const Value& m) {
            if (m.isMat() && m.rows == m.cols) return true;
            fail(m.isMat() ? QStringLiteral("%1 : matrice carrée attendue (%2)").arg(shown, dimText(m))
                           : QStringLiteral("%1 : matrice attendue").arg(shown), false);
            r = Value{};
            return false;
        };
        if (f == "transpose" || f == "transposee" || f == "transposée") {
            if (!need(1, 1)) return true;
            if (!a[0].isMat()) { r = a[0]; return true; }
            QVector<double> m(a[0].m.size());
            for (int i = 0; i < a[0].rows; ++i) for (int j = 0; j < a[0].cols; ++j) m[j * a[0].rows + i] = a[0].m[i * a[0].cols + j];
            r = makeMat(a[0].cols, a[0].rows, m);
            return true;
        }
        if (f == "inv" || f == "inverse") {
            if (!need(1, 1)) return true;
            if (!a[0].isMat()) {                         // inverse d'un nombre
                if (a[0].v == 0) { r = failV(QStringLiteral("division par zéro"), false); return true; }
                r = Value{ 1.0 / a[0].v, a[0].e / (a[0].v * a[0].v) };
                return true;
            }
            if (!square(a[0])) return true;
            QVector<double> inv;
            if (!inverse(a[0].m, a[0].rows, inv)) { r = failV(QStringLiteral("matrice singulière (déterminant nul) : pas d'inverse"), false); return true; }
            r = makeMat(a[0].rows, a[0].rows, inv);
            return true;
        }
        if (f == "det" || f == "determinant" || f == "déterminant") {
            if (!need(1, 1) || !square(a[0])) return true;
            r = Value{ determinant(a[0].m, a[0].rows), 0.0 };
            return true;
        }
        if (f == "trace") {
            if (!need(1, 1) || !square(a[0])) return true;
            double t = 0;
            for (int i = 0; i < a[0].rows; ++i) t += a[0].m[i * a[0].rows + i];
            r = Value{ t, 0.0 };
            return true;
        }
        if (f == "identite" || f == "identité" || f == "eye") {
            if (!need(1, 1)) return true;
            const int n = intArg(a[0], shown, QStringLiteral("la taille"));
            if (!err.isEmpty()) return true;
            if (n < 1 || n > 200) { r = failV(QStringLiteral("%1 : taille de 1 à 200").arg(shown), false); return true; }
            QVector<double> m(n * n, 0.0);
            for (int i = 0; i < n; ++i) m[i * n + i] = 1.0;
            r = makeMat(n, n, m);
            return true;
        }
        if (f == "zeros") {
            if (!need(1, 2)) return true;
            const int rr = intArg(a[0], shown, QStringLiteral("le nombre de lignes"));
            const int cc = a.size() > 1 ? intArg(a[1], shown, QStringLiteral("le nombre de colonnes")) : rr;
            if (!err.isEmpty()) return true;
            if (rr < 1 || cc < 1 || rr * cc > 100000) { r = failV(QStringLiteral("%1 : taille invalide").arg(shown), false); return true; }
            r = makeMat(rr, cc, QVector<double>(rr * cc, 0.0));
            return true;
        }
        if (f == "diag") {
            if (!need(1, 1)) return true;
            const Value& v = a[0];
            if (v.isMat() && v.rows == 1) {              // liste → matrice diagonale
                const int n = v.cols;
                QVector<double> m(n * n, 0.0);
                for (int i = 0; i < n; ++i) m[i * n + i] = v.m[i];
                r = makeMat(n, n, m);
            } else if (v.isMat()) {                      // matrice → sa diagonale
                QVector<double> d;
                for (int i = 0; i < std::min(v.rows, v.cols); ++i) d << v.m[i * v.cols + i];
                r = makeMat(1, int(d.size()), d);
            } else r = v;
            return true;
        }
        if (f == "seq" || f == "sequence" || f == "séquence") {
            if (!need(2, 3)) return true;
            const double from = a[0].v, to = a[1].v, step = a.size() > 2 ? a[2].v : (to >= from ? 1.0 : -1.0);
            if (a[0].isMat() || a[1].isMat() || (a.size() > 2 && a[2].isMat()) || step == 0 || (to - from) / step < 0) {
                r = failV(QStringLiteral("%1(début; fin; pas) : pas non nul, dans le sens de début vers fin").arg(shown), false);
                return true;
            }
            const double cnt = std::floor((to - from) / step + 1e-9) + 1;
            if (cnt > 100000) { r = failV(QStringLiteral("%1 : plus de 100 000 valeurs").arg(shown), false); return true; }
            QVector<double> d;
            for (int i = 0; i < int(cnt); ++i) d << from + i * step;
            r = makeMat(1, int(d.size()), d);
            return true;
        }
        if (f == "longueur" || f == "length") {
            if (!need(1, 1)) return true;
            r = Value{ double(a[0].isMat() ? a[0].m.size() : 1), 0.0 };
            return true;
        }
        if (f == "taille") {
            if (!need(1, 1)) return true;
            r = makeMat(1, 2, { double(a[0].isMat() ? a[0].rows : 1), double(a[0].isMat() ? a[0].cols : 1) });
            return true;
        }
        if (f == "elt" || f == "element" || f == "élément" || f == "ligne" || f == "colonne") {
            const bool one = f == "ligne" || f == "colonne";
            if (!need(2, one ? 2 : 3)) return true;
            const Value& m = a[0];
            if (!m.isMat()) { r = failV(QStringLiteral("%1 : tableau attendu").arg(shown), false); return true; }
            const int i = intArg(a[1], shown, QStringLiteral("l'indice"));
            const int j = a.size() > 2 ? intArg(a[2], shown, QStringLiteral("l'indice")) : 0;
            if (!err.isEmpty()) return true;
            auto bad = [&] { r = failV(QStringLiteral("%1 : indice hors du tableau %2 (les indices commencent à 1)").arg(shown, dimText(m)), false); };
            if (f == "ligne") {
                if (i < 1 || i > m.rows) { bad(); return true; }
                r = makeMat(1, m.cols, m.m.mid((i - 1) * m.cols, m.cols));
            } else if (f == "colonne") {
                if (i < 1 || i > m.cols) { bad(); return true; }
                QVector<double> c;
                for (int k = 0; k < m.rows; ++k) c << m.m[k * m.cols + i - 1];
                r = makeMat(1, m.rows, c);
            } else if (a.size() == 2) {                  // liste : elt(v; i)
                if (i < 1 || i > m.m.size()) { bad(); return true; }
                r = Value{ m.m[i - 1], 0.0 };
            } else {
                if (i < 1 || i > m.rows || j < 1 || j > m.cols) { bad(); return true; }
                r = Value{ m.m[(i - 1) * m.cols + j - 1], 0.0 };
            }
            return true;
        }
        if (f == "produit_matrices" || f == "matmul") {
            if (!need(2, 2)) return true;
            r = matMul(a[0], a[1]);
            return true;
        }
        if (f == "somme_matrices" || f == "matadd") {
            if (!need(2, 2)) return true;
            r = matAddSub(a[0], a[1], 1.0);
            return true;
        }
        const bool wantVals = f == "valeurs_propres" || f == "eigenvalues" || f == "eigval";
        const bool wantVecs = f == "vecteurs_propres" || f == "eigenvectors" || f == "eigvec";
        if (wantVals || wantVecs) {
            if (!need(1, 1) || !square(a[0])) return true;
            const int n = a[0].rows;
            if (n > 100) { r = failV(QStringLiteral("%1 : matrice de 100 × 100 au plus").arg(shown), false); return true; }
            QVector<double> vals, vecs, im(n, 0.0);
            QString method;
            if (symmetric(a[0].m, n)) {
                jacobiEigen(a[0].m, n, vals, vecs);
                method = QStringLiteral("matrice symétrique : valeurs propres réelles, vecteurs orthogonaux (méthode de Jacobi)");
            } else {
                std::vector<double> wr, wi;
                if (!hqrEigen(a[0].m, n, wr, wi)) { r = failV(QStringLiteral("%1 : l'algorithme QR n'a pas convergé").arg(shown), false); return true; }
                vals = QVector<double>(wr.begin(), wr.end());
                im = QVector<double>(wi.begin(), wi.end());
                method = QStringLiteral("matrice non symétrique : réduction de Hessenberg et algorithme QR");
            }
            // Ordre : partie réelle décroissante (puis partie imaginaire décroissante).
            QVector<int> order(n);
            for (int i = 0; i < n; ++i) order[i] = i;
            std::sort(order.begin(), order.end(), [&](int x, int y) {
                if (std::abs(vals[x] - vals[y]) > 1e-12 * std::max(1.0, std::abs(vals[x]))) return vals[x] > vals[y];
                return im[x] > im[y];
            });
            QVector<double> sv, si;
            for (int i : order) { sv << vals[i]; si << im[i]; }
            const bool complexAny = std::any_of(si.begin(), si.end(), [](double v) { return std::abs(v) > 0; });
            QStringList lambdas;
            for (int k = 0; k < n; ++k)
                lambdas << (std::abs(si[k]) > 0 ? QStringLiteral("λ%1 = %2 %3 %4 i").arg(k + 1).arg(format(sv[k]), si[k] < 0 ? QStringLiteral("−") : QStringLiteral("+"), format(std::abs(si[k])))
                                                : QStringLiteral("λ%1 = %2").arg(k + 1).arg(format(sv[k])));
            if (wantVals) {
                r = makeMat(1, n, sv);
                details = method + QStringLiteral(" ; ") + lambdas.join(QStringLiteral(", "));
                if (complexAny) details += QStringLiteral(" (valeurs complexes : la liste donne leur partie réelle)");
                return true;
            }
            if (complexAny) {
                r = failV(QStringLiteral("%1 : valeurs propres complexes (%2) : vecteurs propres non calculés").arg(shown, lambdas.join(QStringLiteral(", "))), false);
                return true;
            }
            QVector<double> out(n * n, 0.0);
            if (!vecs.isEmpty()) {                       // Jacobi : colonnes déjà calculées, remises dans l'ordre
                for (int c = 0; c < n; ++c) for (int i = 0; i < n; ++i) out[i * n + c] = vecs[i * n + order[c]];
            } else {
                for (int c = 0; c < n; ++c) {
                    const QVector<double> v = inverseIteration(a[0].m, n, sv[c]);
                    if (v.isEmpty()) { r = failV(QStringLiteral("%1 : vecteur propre de λ%2 non calculé").arg(shown).arg(c + 1), false); return true; }
                    for (int i = 0; i < n; ++i) out[i * n + c] = v[i];
                }
            }
            for (int c = 0; c < n; ++c) normalizeSign(out, n, c);
            r = makeMat(n, n, out);
            details = method + QStringLiteral(" ; un vecteur propre par colonne (norme 1), dans l'ordre de ") + lambdas.join(QStringLiteral(", "));
            return true;
        }
        if (f == "hist" || f == "histogramme") return histogram(shown, a, r);
        if (f == "courbe" || f == "curve" || f == "nuage" || f == "scatter") return xyPlot(shown, a, r, f == "nuage" || f == "scatter");
        if (f == "boxplot" || f == "boite" || f == "boîte") return boxPlot(shown, a, r);
        return false;
    }

    // hist(x [; classes [; min; max]]) : effectifs par classe (liste) et histogramme dans le panneau.
    // Arguments nommés (01/12/2026) : h = largeur des classes (alias largeur, width, binwidth), n = nombre de classes
    // (alias classes, k, bins), min, max. hist(x; h = 2), hist(x; n = 8), hist(x; h = 5; min = 0; max = 100).
    // Avec h, les classes partent de min (ou de la plus petite valeur) : [min ; min + h[, … ; la dernière contient max.
    bool histogram(const QString& shown, const QVector<Value>& a, Value& r)
    {
        const QString usage = QStringLiteral("%1(liste [; classes [; min; max]]) ou %1(liste; h = largeur [; min = …; max = …])").arg(shown);
        if (a.isEmpty()) { r = failV(QStringLiteral("%1 attend une liste de valeurs").arg(shown), true); return true; }
        auto nameOf = [&](int i) { return i < argNames.size() ? argNames[i] : QString(); };
        // Arguments nommés mis à part ; les autres restent positionnels.
        QVector<Value> pos;
        QStringList posTexts;
        bool hasH = false, hasN = false, hasMin = false, hasMax = false;
        double hNamed = 0, nNamed = 0, minNamed = 0, maxNamed = 0;
        for (int i = 0; i < a.size(); ++i) {
            const QString nm = nameOf(i);
            if (nm.isEmpty()) { pos << a[i]; posTexts << (i < argTexts.size() ? argTexts[i] : QString()); continue; }
            if (i == 0) { r = failV(QStringLiteral("%1 : le premier argument est la liste des valeurs").arg(shown), true); return true; }
            if (a[i].isMat()) { r = failV(QStringLiteral("%1 : « %2 » doit être un nombre").arg(shown, nm), true); return true; }
            bool* seen = nullptr; double* val = nullptr;
            if (nm == "h" || nm == "largeur" || nm == "width" || nm == "binwidth" || nm == "pas") { seen = &hasH; val = &hNamed; }
            else if (nm == "n" || nm == "classes" || nm == "k" || nm == "bins" || nm == "nclasses") { seen = &hasN; val = &nNamed; }
            else if (nm == "min" || nm == "debut" || nm == "début" || nm == "from") { seen = &hasMin; val = &minNamed; }
            else if (nm == "max" || nm == "fin" || nm == "to") { seen = &hasMax; val = &maxNamed; }
            else { r = failV(QStringLiteral("%1 : argument « %2 » inconnu (h, n, min, max)").arg(shown, nm), true); return true; }
            if (*seen) { r = failV(QStringLiteral("%1 : « %2 » donné deux fois").arg(shown, nm), true); return true; }
            *seen = true; *val = a[i].v;
        }
        if (pos.isEmpty()) { r = failV(QStringLiteral("%1 attend une liste de valeurs").arg(shown), true); return true; }
        QVector<double> x;
        QVector<Value> prm;
        if (pos[0].isMat()) { x = pos[0].m; prm = pos.mid(1); }
        else for (const Value& v : pos) x << v.v;        // hist(1; 2; 3…) : toutes les valeurs sont des données
        if (prm.size() > 3 || std::any_of(prm.begin(), prm.end(), [](const Value& v) { return v.isMat(); })) {
            r = failV(usage, true);
            return true;
        }
        // Positionnels : classes, min, max. Un même paramètre ne peut pas être donné des deux façons.
        if ((prm.size() > 0 && (hasN || hasH)) || (prm.size() > 1 && hasMin) || (prm.size() > 2 && hasMax)) {
            r = failV(QStringLiteral("%1 : paramètre donné deux fois (par position et par nom) ; %2").arg(shown, usage), true);
            return true;
        }
        if (hasH && hasN) {
            r = failV(QStringLiteral("%1 : donne soit la largeur h, soit le nombre de classes n, pas les deux").arg(shown), true);
            return true;
        }
        if (hasH && !(hNamed > 0 && std::isfinite(hNamed))) {
            r = failV(QStringLiteral("%1 : la largeur h doit être positive (h = %2)").arg(shown, format(hNamed)), false);
            return true;
        }
        if (prm.size() > 1) { hasMin = true; minNamed = prm[1].v; }
        if (prm.size() > 2) { hasMax = true; maxNamed = prm[2].v; }
        if (prm.size() > 0) { hasN = true; nNamed = prm[0].v; }
        x.erase(std::remove_if(x.begin(), x.end(), [](double v) { return !std::isfinite(v); }), x.end());
        if (x.isEmpty()) { r = failV(QStringLiteral("%1 : aucune valeur").arg(shown), false); return true; }
        std::sort(x.begin(), x.end());
        const int n = int(x.size());
        double lo = hasMin ? minNamed : x.first(), hi = hasMax ? maxNamed : x.last();
        if (hasMin && hasMax && !(hi > lo)) {
            r = failV(QStringLiteral("%1 : max (%2) doit être plus grand que min (%3)").arg(shown, format(hi), format(lo)), false);
            return true;
        }
        int k = 0;
        double w = 0;
        QString rule;
        if (hasH) {                                      // largeur donnée : classes [lo + i h ; lo + (i + 1) h[
            w = hNamed;
            const double span = std::max(0.0, hi - lo);
            const double q = span / w;
            k = std::max(1, int(std::ceil(q - 1e-9 * std::max(1.0, q))));
            if (k > 1000) {
                r = failV(QStringLiteral("%1 : h = %2 donne %3 classes (1000 au plus) ; prends une largeur plus grande").arg(shown, format(w)).arg(k), false);
                return true;
            }
            rule = QStringLiteral("largeur donnée");
        } else {
            if (!(hi > lo)) { lo -= 0.5; hi += 0.5; }
            k = hasN ? int(std::lround(nNamed)) : 0;
            rule = QStringLiteral("nombre de classes donné");
            if (k <= 0 && x.first() == x.last()) { k = 1; rule = QStringLiteral("valeurs toutes égales"); }
            if (k <= 0) {                                // Freedman–Diaconis, sinon Sturges
                const double iqr = quantile7(x, 0.75) - quantile7(x, 0.25);
                const double hf = 2.0 * iqr / std::cbrt(double(n));
                if (hf > 0) { k = int(std::ceil((hi - lo) / hf)); rule = QStringLiteral("règle de Freedman–Diaconis"); }
                else { k = int(std::ceil(std::log2(double(n)))) + 1; rule = QStringLiteral("règle de Sturges"); }
            }
            k = std::clamp(k, 1, 200);
            w = (hi - lo) / k;
        }
        const double top = lo + k * w;                   // borne haute de la dernière classe (= hi sauf avec h)
        QVector<double> counts(k, 0.0), centers(k);
        int outside = 0;
        for (double v : x) {
            if (v < lo || v > hi || v > top + 1e-9 * w) { ++outside; continue; }
            int b = int(std::floor((v - lo) / w + 1e-9));   // arrondi : (0,3 − 0,1) / 0,1 = 1,999… → 3ᵉ classe
            if (b >= k) b = k - 1;                       // la borne haute est dans la dernière classe
            if (b < 0) b = 0;
            counts[b] += 1;
        }
        for (int i = 0; i < k; ++i) centers[i] = lo + (i + 0.5) * w;
        const QString lab = argLabel(posTexts, 0, QStringLiteral("valeurs"));
        plot = QJsonObject{ { "title", QStringLiteral("Histogramme (%1)").arg(lab) }, { "xlabel", lab }, { "ylabel", QStringLiteral("Effectif") },
                            { "yaxis", true },
                            { "series", QJsonArray{ QJsonObject{ { "name", QString() }, { "x", jsonArray(centers) }, { "y", jsonArray(counts) },
                                                                 { "bars", true }, { "barwidth", w } } } } };
        QStringList cs;
        for (double c : counts) cs << QString::number(int(c));
        details = QStringLiteral("%1 valeurs ; %2 classes de largeur %3, de %4 à %5 (%6) ; effectifs : %7%8 ; histogramme dans le panneau "
                                 "de graphiques")
                      .arg(n).arg(k).arg(format(w), format(lo), format(top), rule, cs.join(QStringLiteral(", ")),
                           outside ? QStringLiteral(" ; %1 valeur(s) hors de [min ; max]").arg(outside) : QString());
        r = makeMat(1, k, counts);
        return true;
    }

    // courbe(x; y [; ey]) / courbe(x; y; ex; ey) ; nuage : points seuls.
    bool xyPlot(const QString& shown, const QVector<Value>& a, Value& r, bool scatter)
    {
        if (a.size() < 2 || a.size() > 4) { r = failV(QStringLiteral("%1(x; y [; ey]) ou %1(x; y; ex; ey)").arg(shown), true); return true; }
        const QVector<double> x = elems(a[0]), y = elems(a[1]);
        if (x.size() != y.size()) { r = failV(QStringLiteral("%1 : x et y n'ont pas la même longueur (%2 et %3)").arg(shown).arg(x.size()).arg(y.size()), false); return true; }
        auto errOf = [&](const Value& v, QVector<double>& e, const QString& name) {
            e = elems(v);
            if (e.size() == 1) e = QVector<double>(x.size(), e.first());
            if (e.size() != x.size()) { fail(QStringLiteral("%1 : %2 doit être un nombre ou une liste de %3 valeurs").arg(shown, name).arg(x.size()), false); return false; }
            for (double& d : e) d = std::abs(d);
            return true;
        };
        QVector<double> ex, ey;
        if (a.size() == 3 && !errOf(a[2], ey, QStringLiteral("l'erreur sur y"))) { r = Value{}; return true; }
        if (a.size() == 4 && (!errOf(a[2], ex, QStringLiteral("l'erreur sur x")) || !errOf(a[3], ey, QStringLiteral("l'erreur sur y")))) { r = Value{}; return true; }
        const QString lx = argLabel(argTexts, 0, QStringLiteral("x")), ly = argLabel(argTexts, 1, QStringLiteral("y"));
        QJsonObject se{ { "name", QString() }, { "x", jsonArray(x) }, { "y", jsonArray(y) } };
        if (scatter) se["points"] = true; else se["markers"] = true;
        auto any = [](const QVector<double>& e) { return std::any_of(e.begin(), e.end(), [](double d) { return d > 0; }); };
        if (any(ex)) se["xerr"] = jsonArray(ex);
        if (any(ey)) se["yerr"] = jsonArray(ey);
        plot = QJsonObject{ { "title", QStringLiteral("%1 en fonction de %2").arg(ly, lx) }, { "xlabel", lx }, { "ylabel", ly },
                            { "yaxis", true }, { "yzero", false }, { "series", QJsonArray{ se } } };
        const auto [xmn, xmx] = std::minmax_element(x.begin(), x.end());
        const auto [ymn, ymx] = std::minmax_element(y.begin(), y.end());
        details = QStringLiteral("%1 point(s) ; %2 de %3 à %4 ; %5 de %6 à %7%8 ; graphique dans le panneau de graphiques")
                      .arg(x.size()).arg(lx, format(*xmn), format(*xmx), ly, format(*ymn), format(*ymx),
                           any(ex) || any(ey) ? QStringLiteral(" ; barres d'erreur ±%1%2").arg(any(ex) ? QStringLiteral(" x") : QString(), any(ey) ? QStringLiteral(" y") : QString())
                                              : QString());
        r = Value{ double(x.size()), 0.0 };
        return true;
    }

    // boxplot(a [; b; …]) : une boîte par liste ; résultat : les médianes.
    bool boxPlot(const QString& shown, const QVector<Value>& a, Value& r)
    {
        if (a.isEmpty()) { r = failV(QStringLiteral("%1 attend une ou plusieurs listes").arg(shown), true); return true; }
        QVector<QVector<double>> groups;
        QStringList names;
        if (std::none_of(a.begin(), a.end(), [](const Value& v) { return v.isMat(); })) {
            QVector<double> g;
            for (const Value& v : a) g << v.v;
            groups << g;
            names << QStringLiteral("valeurs");
        } else {
            for (int i = 0; i < a.size(); ++i) {
                groups << elems(a[i]);
                names << argLabel(argTexts, i, QStringLiteral("série %1").arg(i + 1));
            }
        }
        QJsonArray boxes;
        QVector<double> medians;
        QStringList lines;
        for (int g = 0; g < groups.size(); ++g) {
            QVector<double> x = groups[g];
            x.erase(std::remove_if(x.begin(), x.end(), [](double v) { return !std::isfinite(v); }), x.end());
            if (x.isEmpty()) { r = failV(QStringLiteral("%1 : « %2 » ne contient aucune valeur").arg(shown, names[g]), false); return true; }
            std::sort(x.begin(), x.end());
            const double q1 = quantile7(x, 0.25), med = quantile7(x, 0.5), q3 = quantile7(x, 0.75), iqr = q3 - q1;
            const double fenceLo = q1 - 1.5 * iqr, fenceHi = q3 + 1.5 * iqr;
            double low = q1, high = q3;
            QVector<double> outl;
            for (double v : x) {
                if (v < fenceLo || v > fenceHi) { outl << v; continue; }
                low = std::min(low, v);
                high = std::max(high, v);
            }
            boxes.append(QJsonObject{ { "name", names[g] }, { "q1", q1 }, { "median", med }, { "q3", q3 }, { "low", low }, { "high", high },
                                      { "outliers", jsonArray(outl) } });
            medians << med;
            QStringList os;
            for (double o : outl) os << format(o);
            lines << QStringLiteral("%1 : n = %2 ; min %3 ; Q1 %4 ; médiane %5 ; Q3 %6 ; max %7 ; moustaches %8 → %9%10")
                         .arg(names[g]).arg(x.size()).arg(format(x.first()), format(q1), format(med), format(q3), format(x.last()), format(low), format(high))
                         .arg(outl.isEmpty() ? QString() : QStringLiteral(" ; valeurs isolées : ") + os.join(QStringLiteral(", ")));
        }
        plot = QJsonObject{ { "title", groups.size() > 1 ? QStringLiteral("Boîtes à moustaches") : QStringLiteral("Boîte à moustaches (%1)").arg(names.first()) },
                            { "ylabel", groups.size() > 1 ? QString() : names.first() }, { "boxes", boxes } };
        details = lines.join(QStringLiteral(" | ")) + QStringLiteral(" (quartiles de type 7 comme R ; moustaches à 1,5 × l'écart interquartile) ; "
                                                                    "graphique dans le panneau de graphiques");
        r = medians.size() == 1 ? Value{ medians.first(), 0.0 } : makeMat(1, int(medians.size()), medians);
        return true;
    }

    // Fonctions sur des listes de valeurs avec incertitude (statistiques), puis fonctions ordinaires : la valeur est
    // calculée par scalar(), l'incertitude propagée au premier ordre (dérivées numériques, erreurs indépendantes).
    Value callV(const QString& f, const QString& shown, const QVector<Value>& argsIn)
    {
        // Tableaux (30/11/2026) : fonctions matricielles et graphiques, puis statistiques sur les éléments, puis fonctions
        // d'un nombre appliquées à chaque élément.
        {
            Value r;
            if (tableCall(f, shown, argsIn, r)) return r;
        }
        QVector<Value> flatArgs;
        const bool anyMat = std::any_of(argsIn.begin(), argsIn.end(), [](const Value& v) { return v.isMat(); });
        if (anyMat) {
            static const QStringList stats{ "min", "max", "somme", "sum", "moyenne", "mean", "ecart_type", "écart_type", "sd",
                                            "mediane", "médiane", "median" };
            static const QStringList elementwise{ "sqrt", "racine", "exp", "ln", "log", "log10", "abs", "floor", "ceil", "round",
                                                  "arrondi", "sin", "cos", "tan", "asin", "acos", "atan", "sinr", "cosr", "tanr",
                                                  "rad", "deg", "adtobp", "bptoad", "adtob2k", "b2ktoad", "bptob2k", "b2ktobp",
                                                  "adtoka", "katoad", "adtoma", "matoad", "adtobc", "bctoad", "igad" };
            if (stats.contains(f)) {
                // Somme de tableaux de même taille : somme élément par élément (somme de matrices).
                if ((f == "somme" || f == "sum") && argsIn.size() >= 2
                    && std::all_of(argsIn.begin(), argsIn.end(), [&](const Value& v) { return v.isMat() && v.rows == argsIn[0].rows && v.cols == argsIn[0].cols; })) {
                    Value r = argsIn[0];
                    for (int k = 1; k < argsIn.size(); ++k) r = matAddSub(r, argsIn[k], 1.0);
                    return r;
                }
                for (const Value& v : argsIn) {
                    if (v.isMat()) for (double d : v.m) flatArgs << Value{ d, 0.0 };
                    else flatArgs << v;
                }
            } else if (elementwise.contains(f) && argsIn[0].isMat()
                       && std::none_of(argsIn.begin() + 1, argsIn.end(), [](const Value& v) { return v.isMat(); })) {
                Value r = argsIn[0];
                for (double& d : r.m) {
                    QVector<double> xs{ d };
                    for (int k = 1; k < argsIn.size(); ++k) xs << argsIn[k].v;
                    d = scalar(f, shown, xs);
                    if (!err.isEmpty()) return r;
                }
                r.v = r.m.first();
                parts.clear();
                details.clear();
                return r;
            } else {
                return failV(QStringLiteral("%1 n'accepte pas de tableau").arg(shown), false);
            }
        }
        const QVector<Value>& a = anyMat ? flatArgs : argsIn;
        QVector<double> x;
        for (const Value& v : a) x << v.v;
        const bool anyErr = std::any_of(a.begin(), a.end(), [](const Value& v) { return v.e > 0; });
        auto needAtLeast = [&](int n) {
            if (a.size() >= n) return true;
            fail(QStringLiteral("%1 attend au moins %2 valeur%3").arg(shown).arg(n).arg(n > 1 ? "s" : ""), true);
            return false;
        };
        if (f == "val") { if (a.size() != 1) return failV(QStringLiteral("val attend 1 argument"), true); return Value{ a[0].v, 0.0 }; }
        if (f == "err") { if (a.size() != 1) return failV(QStringLiteral("err attend 1 argument"), true); return Value{ a[0].e, 0.0 }; }
        if (f == "min" || f == "max") {
            if (!needAtLeast(1)) return Value{};
            Value r = a[0];
            for (const Value& v : a) if (f == "min" ? v.v < r.v : v.v > r.v) r = v;
            return r;
        }
        if (f == "floor" || f == "ceil" || f == "round" || f == "arrondi") {          // arrondi : l'incertitude est gardée
            const double r = scalar(f, shown, x);
            return Value{ r, a.isEmpty() ? 0.0 : a[0].e };
        }
        if (f == "somme" || f == "sum") {
            if (!needAtLeast(1)) return Value{};
            Value r{ 0.0, 0.0 };
            for (const Value& v : a) r = Value{ r.v + v.v, std::hypot(r.e, v.e) };
            return r;
        }
        if (f == "moyenne" || f == "mean") {
            if (!needAtLeast(1)) return Value{};
            double sm = 0, se = 0;
            for (const Value& v : a) { sm += v.v; se += v.e * v.e; }
            const int n = int(a.size());
            double sd = 0;
            for (const Value& v : a) sd += (v.v - sm / n) * (v.v - sm / n);
            sd = n > 1 ? std::sqrt(sd / (n - 1)) : 0.0;
            parts = { { "moyenne", sm / n }, { "n", double(n) }, { "sd", sd } };
            details = QStringLiteral("n = %1 ; écart-type des valeurs = %2 ; erreur de la moyenne (σ/√n) = %3")
                          .arg(n).arg(format(roundTo(sd, 6)), formatErr(n > 1 ? sd / std::sqrt(double(n)) : 0.0));
            if (anyErr) details += QStringLiteral(" ; ± propagé des erreurs = %1").arg(formatErr(std::sqrt(se) / n));
            return Value{ sm / n, std::sqrt(se) / n };
        }
        if (f == "ecart_type" || f == "écart_type" || f == "sd") {
            if (!needAtLeast(2)) return Value{};
            double m = 0;
            for (double v : x) m += v;
            m /= x.size();
            double s2 = 0;
            for (double v : x) s2 += (v - m) * (v - m);
            return Value{ std::sqrt(s2 / (x.size() - 1)), 0.0 };
        }
        if (f == "mediane" || f == "médiane" || f == "median") {
            if (!needAtLeast(1)) return Value{};
            QVector<double> y = x;
            std::sort(y.begin(), y.end());
            const int n = int(y.size());
            return Value{ n % 2 ? y[n / 2] : 0.5 * (y[n / 2 - 1] + y[n / 2]), 0.0 };
        }
        if (f == "moy_ponderee" || f == "moy_pondérée" || f == "wmean") {             // Ward et Wilson (1978)
            if (!needAtLeast(2)) return Value{};
            for (const Value& v : a)
                if (!(v.e > 0)) return failV(QStringLiteral("%1 : chaque valeur doit avoir une erreur > 0 (ex. 2500 ± 30)").arg(shown), false);
            double sw = 0, swx = 0;
            for (const Value& v : a) { const double w = 1.0 / (v.e * v.e); sw += w; swx += w * v.v; }
            const double m = swx / sw, sm = 1.0 / std::sqrt(sw);
            double T = 0;
            for (const Value& v : a) T += (v.v - m) * (v.v - m) / (v.e * v.e);
            const int df = int(a.size()) - 1;
            const double p = chi2Upper(T, df), crit = chi2Quantile(0.95, df);
            parts = { { "moyenne", m }, { "err", sm }, { "t", T }, { "ddl", double(df) }, { "p", p }, { "seuil", crit } };
            details = QStringLiteral("T = %1 ; χ² à %2 ddl, seuil à 5 % : %3 ; p %4 → %5")
                          .arg(format(roundTo(T, 3)), QString::number(df), format(roundTo(crit, 3)),
                               p < 1e-4 ? QStringLiteral("< 0,0001") : QStringLiteral("= ") + format(roundTo(p, 4)),
                               T < crit ? QStringLiteral("valeurs compatibles (test de Ward et Wilson)")
                                        : QStringLiteral("valeurs NON compatibles au seuil de 5 % : la moyenne pondérée n'a pas de sens"));
            return Value{ m, sm };
        }
        // Conversions qui ont un argument d'erreur : « C14toF14C(2500 ± 30) » = « C14toF14C(2500; 30) ».
        QVector<double> xs = x;
        if ((f == "c14tof14c" || f == "f14ctoc14") && a.size() == 1 && a[0].e > 0) xs = { a[0].v, a[0].e };
        else if ((f == "vadm" || f == "vdm") && a.size() == 2 && a[0].e > 0) xs = { a[0].v, a[0].e, a[1].v };
        const bool errInArgs = xs.size() != x.size();
        const auto outerParts = parts;                  // résultats multiples d'un appel imbriqué : gardés si celui-ci n'en a pas
        const QString outerDetails = details;
        parts.clear();
        details.clear();
        const double r = scalar(f, shown, xs);
        if (!err.isEmpty()) return Value{ r, 0.0 };
        const bool own = !parts.isEmpty();
        for (const auto& pr : std::as_const(parts))
            if (pr.first == QLatin1String("err")) return Value{ r, pr.second };   // erreur calculée par la fonction elle-même
        if (!own) { parts = outerParts; details = outerDetails; }
        if (!anyErr || errInArgs) return Value{ r, 0.0 };
        // Dérivées numériques (différences centrées) ; les détails de l'appel principal sont gardés.
        const auto savedParts = parts;
        const QString savedDetails = details;
        double var = 0.0;
        for (int i = 0; i < a.size(); ++i) {
            if (!(a[i].e > 0)) continue;
            const double h = std::max(std::abs(x[i]) * 1e-6, 1e-6);
            QVector<double> xp = x, xm = x;
            xp[i] += h; xm[i] -= h;
            double fp = scalar(f, shown, xp), fm = scalar(f, shown, xm), d;
            if (!err.isEmpty() || !std::isfinite(fp) || !std::isfinite(fm)) {    // bord du domaine : différence d'un côté
                err.clear(); syntax = false;
                fp = scalar(f, shown, xp);
                if (err.isEmpty() && std::isfinite(fp)) d = (fp - r) / h;
                else { err.clear(); syntax = false; fm = scalar(f, shown, xm); d = (r - fm) / h; }
                if (!err.isEmpty()) { err.clear(); syntax = false; d = 0.0; }
            } else d = (fp - fm) / (2 * h);
            var += d * d * a[i].e * a[i].e;
        }
        parts = savedParts;
        details = savedDetails;
        return Value{ r, std::sqrt(var) };
    }

    // Fonction sur des valeurs exactes (l'incertitude est propagée par callV).
    double scalar(const QString& f, const QString& shown, const QVector<double>& a)
    {
        auto need = [&](int n) {
            if (a.size() == n) return true;
            fail(QStringLiteral("%1 attend %2 argument%3").arg(shown).arg(n).arg(n > 1 ? "s" : ""), true);
            return false;
        };
        auto conv = [&](double v) { return v; };
        if (f == "min" || f == "max") {
            if (a.isEmpty()) return fail(QStringLiteral("%1 attend au moins un argument").arg(shown), true);
            double r = a[0];
            for (double x : a) r = f == "min" ? std::min(r, x) : std::max(r, x);
            return r;
        }
        if (f == "round" || f == "arrondi") {
            if (a.size() != 1 && a.size() != 2) return fail(QStringLiteral("%1 attend 1 ou 2 arguments").arg(shown), true);
            const double k = a.size() == 2 ? std::pow(10.0, std::round(a[1])) : 1.0;
            return std::round(a[0] * k) / k;
        }
        if (f == "atan2") { if (!need(2)) return 0; return std::atan2(a[0], a[1]) / kDeg; }
        auto deg = [](double v) { return format(v) + QStringLiteral("°"); };
        auto range = [&](int lo, int hi) {
            if (a.size() >= lo && a.size() <= hi) return true;
            fail(QStringLiteral("%1 attend %2 à %3 arguments").arg(shown).arg(lo).arg(hi), true);
            return false;
        };
        auto latOk = [&](double l, const char* what) {
            if (l >= -90 && l <= 90) return true;
            fail(QStringLiteral("%1 : %2 hors de [-90 ; 90]").arg(shown, QString::fromLatin1(what)), false);
            return false;
        };
        // ---- angles : degrés, minutes, secondes <-> degrés décimaux (signe porté par les degrés ; sud, ouest négatifs)
        auto dmsText = [](double x) {
            const double t = std::round(std::abs(x) * 3600.0 * 100.0) / 100.0;   // secondes au centième
            const double d = std::floor(t / 3600.0), mn = std::floor((t - d * 3600.0) / 60.0), sc = t - d * 3600.0 - mn * 60.0;
            QString s = format(std::round(sc * 100.0) / 100.0);
            if (sc < 10) s.prepend(QLatin1Char('0'));
            return QStringLiteral("%1%2° %3′ %4″").arg(x < 0 && t > 0 ? QStringLiteral("−") : QString(), format(d),
                                                     QStringLiteral("%1").arg(int(mn), 2, 10, QLatin1Char('0')), s);
        };
        if (f == "dms") {
            if (!range(1, 4)) return 0;
            const double mn = a.size() > 1 ? a[1] : 0.0, sc = a.size() > 2 ? a[2] : 0.0;
            // 4e argument : signe (-1 = sud ou ouest), mis par la notation écrite (« W 00° 05′ » : -0 n'existe pas).
            const double sg = a.size() > 3 ? (a[3] < 0 ? -1.0 : 1.0) : (a[0] < 0 ? -1.0 : 1.0);
            if (mn < 0 || mn >= 60 || sc < 0 || sc >= 60)
                return fail(QStringLiteral("%1 : minutes et secondes doivent être dans [0 ; 60[").arg(shown), false);
            const double r = sg * (std::abs(a[0]) + mn / 60.0 + sc / 3600.0);
            parts = { { "dd", r } };                   // garde les détails (voir callV)
            details = QStringLiteral("%1 = %2 en degrés décimaux").arg(dmsText(r), deg(r));
            return r;
        }
        if (f == "ddtodms") {
            if (!need(1)) return 0;
            const double t = std::round(std::abs(a[0]) * 3600.0 * 100.0) / 100.0;
            const double d = std::floor(t / 3600.0), mn = std::floor((t - d * 3600.0) / 60.0);
            parts = { { "dd", a[0] }, { "d", a[0] < 0 ? -d : d }, { "m", mn }, { "s", t - d * 3600.0 - mn * 60.0 } };
            details = QStringLiteral("%1 = %2").arg(deg(a[0]), dmsText(a[0]));
            return a[0];
        }
        // ---- radiocarbone : âge conventionnel <-> F14C (formules de ChronoModel, erreur dissymétrique ramenée au côté ancien)
        if (f == "c14tof14c") {
            if (!range(1, 2)) return 0;
            const double F = craToF14C(a[0]);
            parts = { { "f14c", F } };
            details = QStringLiteral("F14C = %1").arg(format(F));
            if (a.size() == 2) {
                const double e = errCraToErrF14C(a[1], a[0]);
                parts << qMakePair(QStringLiteral("err"), e);
                details += QStringLiteral(" ± %1").arg(format(e));
            }
            return F;
        }
        if (f == "f14ctoc14") {
            if (!range(1, 2)) return 0;
            if (a[0] <= 0) return fail(QStringLiteral("F14C doit être > 0"), false);
            const double age = f14cToCra(a[0]);
            parts = { { "age", age } };
            details = QStringLiteral("âge 14C = %1 BP").arg(format(age));
            if (a.size() == 2) {
                if (a[1] <= 0 || a[1] >= a[0]) return fail(QStringLiteral("erreur F14C : 0 < erreur < F14C"), false);
                const double e = errF14CToErrCra(a[1], a[0]);
                parts << qMakePair(QStringLiteral("err"), e);
                details = QStringLiteral("âge 14C = %1 ± %2 BP").arg(format(age), format(e));
            }
            return age;
        }
        // ---- archéomagnétisme
        if (f == "igad") { if (!need(1) || !latOk(a[0], "latitude")) return 0; return gadInclination(a[0]); }
        // Site de référence omis : Paris (48.856614° N, 2.3522219° E), dit dans le détail du calcul.
        const QString parisNote = QStringLiteral(" ; référence : Paris, %1° N, %2° E, par défaut").arg(format(kParisLat), format(kParisLon));
        if (f == "reducgad") {                                      // I_ref = I + I_GAD(ref) − I_GAD(site)
            if (!range(2, 3) || !latOk(a[1], "latitude du site") || (a.size() == 3 && !latOk(a[2], "latitude de référence"))) return 0;
            const double latRef = a.size() == 3 ? a[2] : kParisLat;
            const double r = a[0] + gadInclination(latRef) - gadInclination(a[1]);
            details = QStringLiteral("I réduite = %1 (I GAD : %2 au site, %3 à la référence%4)")
                          .arg(deg(r), deg(gadInclination(a[1])), deg(gadInclination(latRef)), a.size() == 3 ? QString() : parisNote);
            parts = { { "i", r } };
            return r;
        }
        if (f == "vgp") {
            if (!range(4, 5) || !latOk(a[0], "latitude du site")) return 0;
            double lat = 0, lon = 0, p = 0;
            directionToPole(a[0], a[1], a[2], a[3], lat, lon, p);
            parts = { { "lat", lat }, { "lon", lon } };
            details = QStringLiteral("pôle : latitude %1, longitude %2").arg(deg(lat), deg(lon));
            if (a.size() == 5) {
                const double dp = 0.5 * a[4] * (1.0 + 3.0 * std::pow(std::cos(p * kDeg), 2));
                const double dm = a[4] * std::sin(p * kDeg) / std::cos(a[3] * kDeg);
                parts << qMakePair(QStringLiteral("dp"), dp) << qMakePair(QStringLiteral("dm"), dm);
                details += QStringLiteral(" ; dp = %1, dm = %2").arg(deg(dp), deg(dm));
            }
            return lat;
        }
        if (f == "vgptodi") {
            if (!need(4) || !latOk(a[0], "latitude du pôle") || !latOk(a[2], "latitude du site")) return 0;
            double D = 0, I = 0;
            poleToDirection(a[0], a[1], a[2], a[3], D, I);
            parts = { { "i", I }, { "d", D } };
            details = QStringLiteral("D = %1, I = %2").arg(deg(D), deg(I));
            return I;
        }
        if (f == "reducvgp") {                                      // site -> VGP -> site de référence
            if (a.size() != 4 && a.size() != 6) {
                fail(QStringLiteral("%1 attend 4 arguments (latSite ; lonSite ; D ; I, référence Paris) ou 6 (… ; latRef ; lonRef)").arg(shown), true);
                return 0;
            }
            if (!latOk(a[0], "latitude du site") || (a.size() == 6 && !latOk(a[4], "latitude de référence"))) return 0;
            const double latRef = a.size() == 6 ? a[4] : kParisLat, lonRef = a.size() == 6 ? a[5] : kParisLon;
            double lat = 0, lon = 0, p = 0, D = 0, I = 0;
            directionToPole(a[0], a[1], a[2], a[3], lat, lon, p);
            poleToDirection(lat, lon, latRef, lonRef, D, I);
            parts = { { "i", I }, { "d", D } };
            details = QStringLiteral("D réduite = %1, I réduite = %2 (VGP : %3, %4%5)")
                          .arg(deg(D), deg(I), deg(lat), deg(lon), a.size() == 6 ? QString() : parisNote);
            return I;
        }
        if (f == "vadm" || f == "vdm") {                             // (F; λ) ou (F; σF; λ) ; VDM : λ magnétique d'après I
            if (!range(2, 3)) return 0;
            const double F = a[0], x = a.last();
            if (f == "vadm" && !latOk(x, "latitude")) return 0;
            const double lat = f == "vadm" ? x : std::atan(std::tan(x * kDeg) / 2.0) / kDeg;
            const double m = dipoleMoment(F, lat);
            parts = { { "m", m } };
            details = QStringLiteral("%1 = %2 × 10²² A·m²").arg(f.toUpper(), format(m));
            if (a.size() == 3) {
                const double e = m * a[1] / F;
                parts << qMakePair(QStringLiteral("err"), e);
                details = QStringLiteral("%1 = %2 ± %3 × 10²² A·m²").arg(f.toUpper(), format(m), format(e));
            }
            if (f == "vdm") details += QStringLiteral(" (latitude magnétique %1)").arg(deg(lat));
            return m;
        }
        if (f == "vadmtof") {
            if (!need(2) || !latOk(a[1], "latitude")) return 0;
            return a[0] / dipoleMoment(1.0, a[1]);                  // F (µT) donnant ce VADM à cette latitude
        }
        if (f == "reducvadm") {                                     // F_ref = F √(1+3 sin² λref) / √(1+3 sin² λ)
            if (!range(2, 3) || !latOk(a[1], "latitude du site") || (a.size() == 3 && !latOk(a[2], "latitude de référence"))) return 0;
            const double latRef = a.size() == 3 ? a[2] : kParisLat;
            const double r = a[0] * dipoleMoment(1.0, a[1]) / dipoleMoment(1.0, latRef);
            details = QStringLiteral("F réduite = %1 µT (même VADM : %2 × 10²² A·m²%3)")
                          .arg(format(r), format(dipoleMoment(a[0], a[1])), a.size() == 3 ? QString() : parisNote);
            parts = { { "f", r } };
            return r;
        }
        if (!functionNames().contains(f)) return fail(QStringLiteral("fonction inconnue « %1 »").arg(shown), true);
        if (!need(1)) return 0;
        const double x = a[0];
        if (f == "sqrt" || f == "racine") return x < 0 ? fail(QStringLiteral("racine d'un nombre négatif"), false) : std::sqrt(x);
        if (f == "exp")   return std::exp(x);
        if (f == "ln")    return x <= 0 ? fail(QStringLiteral("logarithme d'un nombre ≤ 0"), false) : std::log(x);
        if (f == "log" || f == "log10") return x <= 0 ? fail(QStringLiteral("logarithme d'un nombre ≤ 0"), false) : std::log10(x);
        if (f == "abs")   return std::abs(x);
        if (f == "floor") return std::floor(x);
        if (f == "ceil")  return std::ceil(x);
        if (f == "sin")   return std::sin(x * kDeg);
        if (f == "cos")   return std::cos(x * kDeg);
        if (f == "tan")   return std::tan(x * kDeg);
        if (f == "asin" || f == "acos") {
            if (x < -1 || x > 1) return fail(QStringLiteral("%1 : argument hors de [-1 ; 1]").arg(shown), false);
            return (f == "asin" ? std::asin(x) : std::acos(x)) / kDeg;
        }
        if (f == "atan")  return std::atan(x) / kDeg;
        if (f == "sinr")  return std::sin(x);
        if (f == "cosr")  return std::cos(x);
        if (f == "tanr")  return std::tan(x);
        if (f == "rad")   { parts = { { "rad", x * kDeg } }; details = QStringLiteral("%1° = %2 rad").arg(format(x), format(x * kDeg)); return x * kDeg; }
        if (f == "deg")   { parts = { { "deg", x / kDeg } }; details = QStringLiteral("%1 rad = %2°").arg(format(x), format(x / kDeg)); return x / kDeg; }
        // Dates : AD = année calendaire signée (BC/AD de ChronoModel) ; mêmes formules que les formats d'affichage.
        if (f == "adtobp")  return conv(dateformat::convert(x, DateFormat::CalBP));
        if (f == "bptoad")  return dateformat::toCalendar(x, DateFormat::CalBP);
        if (f == "adtob2k") return dateformat::convert(x, DateFormat::CalB2K);
        if (f == "b2ktoad") return dateformat::toCalendar(x, DateFormat::CalB2K);
        if (f == "bptob2k") return x + 50.0;
        if (f == "b2ktobp") return x - 50.0;
        if (f == "adtoka")  return dateformat::convert(x, DateFormat::Ka);
        if (f == "katoad")  return dateformat::toCalendar(x, DateFormat::Ka);
        if (f == "adtoma")  return dateformat::convert(x, DateFormat::Ma);
        if (f == "matoad")  return dateformat::toCalendar(x, DateFormat::Ma);
        if (f == "adtobc")  return x >= 1 ? fail(QStringLiteral("ADtoBC : %1 est une année après J.-C.").arg(format(x)), false) : 1.0 - x;
        if (f == "bctoad")  return x < 1 ? fail(QStringLiteral("BCtoAD : l'année av. J.-C. doit être ≥ 1"), false) : 1.0 - x;
        return fail(QStringLiteral("fonction inconnue « %1 »").arg(shown), true);
    }
};

QString Calculator::format(double v)
{
    if (std::isnan(v)) return QStringLiteral("indéfini");
    if (std::isinf(v)) return v > 0 ? QStringLiteral("∞") : QStringLiteral("−∞");
    if (v == 0.0) v = 0.0;                                     // pas de « -0 »
    QString t = QString::number(v, 'g', 12);
    t.replace(QLatin1Char('.'), QLatin1Char(','));
    return t;
}

QString Calculator::formatErr(double e)
{
    if (!(e > 0) || !std::isfinite(e)) return format(e);
    const int dec = std::max(0, 1 - int(std::floor(std::log10(e))));
    return format(roundTo(e, dec));
}

QString Calculator::formatValue(double v, double e)
{
    if (!(e > 0) || !std::isfinite(e)) return format(v);
    const int dec = std::max(0, 1 - int(std::floor(std::log10(e))));
    double rv = roundTo(v, dec);
    if (rv == 0.0) rv = 0.0;                                   // pas de « -0 »
    QString t = QString::number(rv, 'f', dec);
    t.replace(QLatin1Char('.'), QLatin1Char(','));
    QString te = QString::number(roundTo(e, dec), 'f', dec);
    te.replace(QLatin1Char('.'), QLatin1Char(','));
    return t + QStringLiteral(" ± ") + te;
}

QString Calculator::formatMatrix(const QVector<double>& m, int rows, int cols)
{
    auto row = [&](int i) {
        QStringList c;
        for (int j = 0; j < cols; ++j) c << format(m[i * cols + j]);
        return QLatin1Char('[') + c.join(QStringLiteral("; ")) + QLatin1Char(']');
    };
    if (rows == 1) return row(0);
    QStringList r;
    for (int i = 0; i < rows; ++i) r << row(i);
    return QLatin1Char('[') + r.join(QStringLiteral("; ")) + QLatin1Char(']');
}

QString Calculator::matrixHtml(const QVector<double>& m, int rows, int cols)
{
    const int maxShown = 50;
    QString h = QStringLiteral("<table border='1' cellspacing='0' cellpadding='3' style='border-collapse:collapse'>");
    for (int i = 0; i < std::min(rows, maxShown); ++i) {
        h += QStringLiteral("<tr>");
        for (int j = 0; j < std::min(cols, maxShown); ++j) h += QStringLiteral("<td align='right'>%1</td>").arg(format(m[i * cols + j]));
        if (cols > maxShown) h += QStringLiteral("<td>…</td>");
        h += QStringLiteral("</tr>");
    }
    if (rows > maxShown) h += QStringLiteral("<tr><td colspan='%1'>… (%2 lignes)</td></tr>").arg(std::min(cols, maxShown) + 1).arg(rows);
    h += QStringLiteral("</table>");
    return h;
}

QString Calculator::shownResult(const Line& l)
{
    if (l.isMatrix())
        return (l.rows > 1 ? QStringLiteral("matrice %1×%2 ").arg(l.rows).arg(l.cols)
                           : QStringLiteral("liste de %1 valeur%2 ").arg(l.cols).arg(l.cols > 1 ? "s" : ""))
               + formatMatrix(l.matrix, l.rows, l.cols);
    return formatValue(l.value, l.uncertainty);
}

QString Calculator::stripPrompt(const QString& text)
{
    QString t = text.trimmed();
    static const QRegularExpression prefix(QStringLiteral(
        R"(^(?:calcule[rz]?|calcul|combien\s+(?:font|fait|vaut)|que\s+vaut|quel\s+est\s+le\s+r[ée]sultat\s+de|[ée]value[rz]?|compute|calculate)\s*:?\s*)"),
        QRegularExpression::CaseInsensitiveOption);
    t.remove(prefix);
    static const QRegularExpression suffix(QStringLiteral(R"(\s*[=?]+\s*$)"));
    t.remove(suffix);
    return t.trimmed();
}

QStringList Calculator::splitStatements(const QString& text)
{
    QStringList out;
    QString cur;
    int depth = 0;
    for (const QChar c : text) {
        if (c == QLatin1Char('(') || c == QLatin1Char('[')) ++depth;
        else if (c == QLatin1Char(')') || c == QLatin1Char(']')) depth = std::max(0, depth - 1);
        // Un tableau peut s'écrire sur plusieurs lignes : le retour à la ligne ne coupe pas l'instruction dans des crochets.
        if ((c == QLatin1Char('\n') && depth == 0) || (c == QLatin1Char(';') && depth == 0)) {
            if (!cur.trimmed().isEmpty()) out << cur.trimmed();
            cur.clear();
            continue;
        }
        cur += c;
    }
    if (!cur.trimmed().isEmpty()) out << cur.trimmed();
    return out;
}

QVector<Calculator::Line> Calculator::evaluate(const QString& text)
{
    QVector<Line> out;
    static const QRegularExpression assign(QStringLiteral(R"(^\s*([A-Za-z_][A-Za-z0-9_]*)\s*=(?!=)\s*)"));
    for (const QString& st : splitStatements(stripPrompt(text))) {
        Line l;
        l.expr = st;
        QString body = st;
        const auto m = assign.match(st);
        if (m.hasMatch()) {
            l.variable = m.captured(1).toLower();
            body = st.mid(m.capturedEnd());
            if (reservedNames().contains(l.variable)) {
                l.error = QStringLiteral("« %1 » est un nom réservé").arg(m.captured(1));
                l.syntax = true;
                out << l;
                continue;
            }
        }
        // Instruction qui commence par un opérateur (« +20 », « /3 », « * 2 », « - 5 ») : elle continue le résultat précédent,
        // comme une calculatrice de poche (prompt réel du 16/11/2026 : « +20 /2 » calculé 10 au lieu de ans + 20/2).
        // « -5 » collé reste un nombre négatif ; « - 5 » (espace) est une soustraction.
        static const QRegularExpression continues(QStringLiteral(R"(^\s*(?:[+*/^×÷]|[-−]\s))"));
        bool fromAns = false;
        if (hasAns_ && l.variable.isEmpty() && continues.match(body).hasMatch()) {
            body = QStringLiteral("ans ") + body.trimmed();
            l.expr = body;
            fromAns = true;
        }
        body = angleNotation(body);                  // 48° 06′ 51″ N → (dms(48;06;51))
        Eval e(body, vars_, ans_, hasAns_);
        const Value val = e.expr();
        const double v = val.isMat() ? 0.0 : val.v;
        if (e.err.isEmpty() && e.pos < body.size()) {
            e.skip();
            if (e.pos < body.size()) e.fail(QStringLiteral("caractère inattendu « %1 »").arg(body.mid(e.pos, 1)), true);
        }
        if (!e.err.isEmpty()) {
            l.error = e.err;
            l.syntax = e.syntax;
        } else if (val.isMat()) {                    // tableau (30/11/2026)
            if (std::any_of(val.m.begin(), val.m.end(), [](double x) { return !std::isfinite(x); })) {
                l.error = QStringLiteral("résultat non fini dans le tableau");
            } else {
                l.ok = true;
                l.matrix = val.m;
                l.rows = val.rows;
                l.cols = val.cols;
                l.details = e.details;
                l.plot = e.plot;
                if (!l.variable.isEmpty()) vars_[l.variable] = val;
                ans_ = val;
                hasAns_ = true;
            }
        } else if (!std::isfinite(v)) {
            l.error = QStringLiteral("résultat non fini");
        } else {
            l.ok = true;
            l.value = v;
            l.uncertainty = std::isfinite(val.e) ? val.e : 0.0;
            l.parts = e.parts;
            l.details = e.details;
            l.plot = e.plot;
            if (fromAns && l.details.isEmpty()) l.details = QStringLiteral("ans = %1").arg(formatValue(ans_.v, ans_.e));
            if (!l.variable.isEmpty()) {
                vars_[l.variable] = Value{ v, l.uncertainty };
                for (int k = 1; k < e.parts.size(); ++k)
                    vars_[l.variable + QLatin1Char('_') + e.parts[k].first] = Value{ e.parts[k].second, 0.0 };
            }
            ans_ = Value{ v, l.uncertainty };
            hasAns_ = true;
        }
        out << l;
    }
    return out;
}

QString Calculator::fromWords(const QString& text)
{
    QString t = text.trimmed().toLower().normalized(QString::NormalizationForm_D);
    t.remove(QRegularExpression(QStringLiteral("[\\x{0300}-\\x{036f}]")));
    t.replace(QChar(0x2019), QLatin1Char('\''));
    t.replace(QChar(0x2212), QLatin1Char('-'));
    if (t.isEmpty() || t.contains(QLatin1Char('\n'))) return QString();
    static const QRegularExpression polite(QStringLiteral(R"(\b(?:s'il (?:te|vous) pla[iî]t|stp|svp|merci|please)\b)"));
    t.remove(polite);
    static const QRegularExpression tail(QStringLiteral(R"([\s?!.=,;:]+$)"));
    t.remove(tail);
    t = t.simplified();

    // Mot de commande en tête, faute de frappe d'une lettre tolérée (« calcuk ») : retiré.
    {
        static const QStringList cmds{ "calcul", "calcule", "calculer", "calculez", "evalue", "evaluer", "compute", "calculate" };
        const qsizetype sp = t.indexOf(QLatin1Char(' '));
        const QString w = sp < 0 ? t : t.left(sp);
        if (w.size() >= 5)
            for (const QString& c : cmds)
                if (fuzzy::distance(w, c, 1) <= 1) { t = sp < 0 ? QString() : t.mid(sp + 1); break; }
    }
    static const QRegularExpression lead(QStringLiteral(
        R"(^(?:(?:combien\s+(?:font|fait|vaut)|que\s+vaut|quel(?:le)?\s+est|donne[sz]?(?:[\s-]moi)?|what\s+is)\s+)?(?:la\s+|le\s+|l'|the\s+)?)"));
    t.remove(lead);
    t = t.simplified();
    if (t.isEmpty()) return QString();

    // Degrés <-> radians (16/11/2026) : « convertis 45 degrés en radians », « 45° en radians », « 1,2 rad en degrés »,
    // « convertis en degrés π/4 radians », « 0,5 rad en degrés minutes secondes ». Verbe facultatif.
    {
        static const QRegularExpression convR(QStringLiteral(R"(^(?:conver\w*|transform\w*|passe[rz]?|exprime[rz]?|convert)\s+)"));
        static const QString radW = QStringLiteral(R"((?:radians?|rad))");
        static const QString degW = QStringLiteral(R"((?:degres?|degrees?|deg))");
        static const QString dmsW = QStringLiteral(R"((\s+minutes?[\s,-]+(?:et\s+|and\s+)?(?:secondes?|seconds?))?)");
        static const QString to = QStringLiteral(R"(\s+(?:en|to|into|in)\s+)");
        static const QRegularExpression toRad(QStringLiteral(R"(^(.+?)(?:\s*)") + degW + QStringLiteral(")?") + to + radW + QStringLiteral("$"));
        static const QRegularExpression toRadHead(QStringLiteral(R"(^(?:en|to|into|in)\s+)") + radW + QStringLiteral(R"(\s+(?:de\s+|d'|of\s+)?(.+?)(?:\s*)") + degW + QStringLiteral(")?$"));
        static const QRegularExpression toDeg(QStringLiteral(R"(^(.+?)\s*)") + radW + to + degW + QStringLiteral(R"((?:\s+decima\w*)?)") + dmsW + QStringLiteral("$"));
        static const QRegularExpression toDegHead(QStringLiteral(R"(^(?:en|to|into|in)\s+)") + degW + QStringLiteral(R"((?:\s+decima\w*)?)") + dmsW
                                                  + QStringLiteral(R"(\s+(?:de\s+|d'|of\s+)?(.+?)\s*)") + radW + QStringLiteral("$"));
        QString u = t;
        u.remove(convR);
        auto arg = [](QString v) {
            v.replace(QRegularExpression(QStringLiteral(R"((\d),(\d))")), QStringLiteral("\\1.\\2"));
            return v.trimmed();
        };
        QRegularExpressionMatch m;
        if ((m = toRad.match(u)).hasMatch() && !arg(m.captured(1)).isEmpty())
            return QStringLiteral("rad(%1)").arg(arg(m.captured(1)));
        if ((m = toRadHead.match(u)).hasMatch() && !arg(m.captured(1)).isEmpty())
            return QStringLiteral("rad(%1)").arg(arg(m.captured(1)));
        const bool head = !(m = toDeg.match(u)).hasMatch() && (m = toDegHead.match(u)).hasMatch();
        if (m.hasMatch()) {
            const QString x = arg(m.captured(head ? 2 : 1)), dms = m.captured(head ? 1 : 2);
            if (!x.isEmpty()) return dms.isEmpty() ? QStringLiteral("deg(%1)").arg(x) : QStringLiteral("ddtodms(deg(%1))").arg(x);
        }
    }

    // Conversion d'angle (16/11/2026) : « convertis en degrés décimaux W 00° 05' 52'' », « 48° 06′ 51″ N en degrés
    // décimaux », « convertis -0,0978 en degrés minutes secondes ». La notation d'angle est traduite par evaluate.
    bool angle = false;
    {
        static const QString conv = QStringLiteral(R"((?:conver\w*|transform\w*|passe[rz]?|exprime[rz]?|donne[sz]?|ecri[st]?|convert)\s+)");
        static const QString into = QStringLiteral(R"((?:(?:en|de|des|vers|to|into|in)\s+)?)");
        static const QString dd = QStringLiteral(R"((?:degres?\s+decima\w*|decimal\s+degrees?|dd))");
        static const QString dms = QStringLiteral(R"((?:degres?[\s,-]+minutes?[\s,-]+(?:et\s+)?secondes?|degrees?[\s,-]+minutes?[\s,-]+(?:and\s+)?seconds?|dms|sexagesima\w*))");
        const QRegularExpression ddHead(QStringLiteral("^") + conv + into + dd + QStringLiteral(R"(\s*(?:de\s+|d'|du\s+|:)?\s*)"));
        const QRegularExpression ddTail(QStringLiteral(R"(\s+(?:en|to|into|in)\s+)") + dd + QStringLiteral("$"));
        const QRegularExpression dmsHead(QStringLiteral("^") + conv + into + dms + QStringLiteral(R"(\s*(?:de\s+|d'|du\s+|:)?\s*)"));
        const QRegularExpression dmsTail(QStringLiteral(R"(\s+(?:en|to|into|in)\s+)") + dms + QStringLiteral("$"));
        const QRegularExpression convHead(QStringLiteral("^") + conv);
        if (t.contains(QRegularExpression(dmsHead.pattern())) || t.contains(dmsTail)) {
            t.remove(dmsHead); t.remove(dmsTail); t.remove(convHead);
            t.replace(QRegularExpression(QStringLiteral(R"((\d),(\d))")), QStringLiteral("\\1.\\2"));
            t = t.simplified();
            return t.isEmpty() ? QString() : QStringLiteral("ddtodms(%1)").arg(t);
        }
        if (t.contains(ddHead) || t.contains(ddTail)) {
            t.remove(ddHead); t.remove(ddTail); t.remove(convHead);
            t = t.simplified();
            angle = !t.isEmpty();
        } else if (t.contains(QChar(0x00B0)) && t.contains(convHead)) {     // « convertis 48° 06′ 51″ N »
            t.remove(convHead);
            t = t.simplified();
            angle = !t.isEmpty();
        }
    }

    t.replace(QRegularExpression(QStringLiteral(R"((\d),(\d))")), QStringLiteral("\\1.\\2"));   // 2,5 → 2.5 (argument de fonction)

    // Opérande : nombre, appel de fonction déjà traduit (un niveau de parenthèses) ou parenthèse.
    const QString X = QStringLiteral(R"((-?\d+(?:\.\d+)?|[a-z0-9_]+\([^()]*\)|\([^()]*\)))");
    const QString de = QStringLiteral(R"((?:\s+(?:de\s+|d'|of\s+)|\s+|(?<=')))");
    struct Rule { QString re, out; };
    const QVector<Rule> rules{
        { R"(\bracines?\s+cubiques?)" + de + X, "(\\1)^(1/3)" },
        { R"(\bcube\s+root)" + de + X, "(\\1)^(1/3)" },
        { R"(\bracines?(?:\s+carree?s?)?)" + de + X, "sqrt(\\1)" },      // « carré » : faute courante
        { R"(\bsquare\s+root)" + de + X, "sqrt(\\1)" },
        { R"(\b(?:logarithmes?|log)\s+(?:neperiens?|naturels?|natural))" + de + X, "ln(\\1)" },
        { R"(\bln)" + de + X, "ln(\\1)" },
        { R"(\b(?:logarithmes?(?:\s+decimale?s?)?|log(?:\s+decimale?s?)?))" + de + X, "log10(\\1)" },
        { R"(\b(?:exponentielles?|exponential|exp))" + de + X, "exp(\\1)" },
        { R"(\b(?:valeurs?\s+absolues?|absolute\s+value))" + de + X, "abs(\\1)" },
        { R"(\b(?:sinus|sine|sin))" + de + X, "sin(\\1)" },
        { R"(\b(?:cosinus|cosine|cos))" + de + X, "cos(\\1)" },
        { R"(\b(?:tangentes?|tangent|tan))" + de + X, "tan(\\1)" },
        { R"(\b(?:carres?|square))" + de + X, "(\\1)^2" },
        { R"(\bcube)" + de + X, "(\\1)^3" },
        { X + R"(\s+(?:au\s+carre|squared))", "(\\1)^2" },
        { X + R"(\s+(?:au\s+cube|cubed))", "(\\1)^3" },
        { X + R"(\s+(?:(?:a\s+la\s+|to\s+the\s+)?puissance|(?:to\s+the\s+)?power(?:\s+of)?|exposant)\s+)" + X, "(\\1)^(\\2)" },
        { X + R"(\s+(?:fois|multiplie\s+par|times|multiplied\s+by)\s+)" + X, "\\1*\\2" },
        { X + R"(\s+(?:divise\s+par|divided\s+by)\s+)" + X, "\\1/\\2" },
        { X + R"(\s+(?:plus)\s+)" + X, "\\1+\\2" },
        { X + R"(\s+(?:moins|minus)\s+)" + X, "\\1-\\2" },
    };
    bool changed = false;
    for (int guard = 0; guard < 12; ++guard) {
        bool any = false;
        for (const Rule& r : rules) {
            const QRegularExpression re(r.re);
            const QString before = t;
            t.replace(re, r.out);
            if (t != before) { any = true; break; }        // une règle à la fois, puis on recommence (imbrication)
        }
        if (!any) break;
        changed = true;
    }
    return changed || angle ? t.simplified() : QString();
}

bool Calculator::isCalculation(const QString& text) const
{
    const QString t = stripPrompt(text);
    if (t.isEmpty()) return false;
    // Il faut une opération : opérateur (hors signe initial), fonction, affectation ou carré. Un « ± » ne compte pas :
    // « 3560 +- 20 » seul est une mesure (datation), pas un calcul ; une unité ou un nom de méthode (« BP », « C14 »)
    // donne de toute façon un nom inconnu.
    static const QRegularExpression pm(QStringLiteral(R"(\+\s*/\s*-|\+\s*-|±)"));
    static const QRegularExpression op(QStringLiteral(R"([-+*/^×÷²=(−°\[])"));
    QString rest = t;
    rest.replace(pm, QStringLiteral(" "));
    rest.remove(QRegularExpression(QStringLiteral(R"(^[\s\-−+]+)")));
    // « +20 », « /3 », « - 5 » après un résultat : suite du calcul précédent (voir evaluate).
    static const QRegularExpression continues(QStringLiteral(R"(^\s*(?:[+*/^×÷]|[-−]\s))"));
    const bool fromAns = hasAns_ && continues.match(t).hasMatch();
    if (!fromAns && !op.match(rest).hasMatch()) return false;
    Calculator dry = *this;                        // essai à blanc : les variables du texte sont connues ligne après ligne
    const QVector<Line> lines = dry.evaluate(text);
    if (lines.isEmpty()) return false;
    for (const Line& l : lines) if (l.syntax) return false;
    return true;
}

} // namespace seldon
