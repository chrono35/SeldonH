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

// Calculator : petite calculatrice locale de SeldonH. Une question qui n'est qu'un calcul (« 2+3 », « sqrt(30^2+40^2) »,
// « a = 3560 » puis « ADtoBP(a) ») est calculée ici, sans le modèle de langage.
//
//   nombres      12  1.5  1,5  1e3  2,5E-2 ; dans une fonction, « , » sépare les arguments sauf s'ils sont séparés par
//                « ; » : moyenne(15,6; 12) a deux arguments, 15,6 et 12 ; max(1,5) en a deux, 1 et 5
//   opérateurs   + - * / ^ (puissance, aussi **), × ÷, parenthèses ; moins unaire : -2^2 = -4
//   fonctions    sqrt racine exp ln log log10 abs round(x[;n]) arrondi floor ceil min max (plusieurs arguments)
//                sin cos tan asin acos atan atan2(y;x) en degrés ; rad(x) deg(x) ; sinr cosr tanr en radians
//   constantes   pi (π), e ; ans = dernier résultat
//   variables    nom = expression (gardées dans la conversation)
//   dates        AD = année calendaire signée (BC/AD de ChronoModel, 0 = 1 av. J.-C.) :
//                ADtoBP BPtoAD (âge cal BP = 1950 − AD), ADtoB2K B2KtoAD (2000 − AD), BPtoB2K B2KtoBP,
//                ADtoKa KatoAD (−AD / 1000), ADtoMa MatoAD, ADtoBC BCtoAD (an av. J.-C. = 1 − AD)
//   radiocarbone C14toF14C(âge [; erreur]) F14CtoC14(F14C [; erreur]) : 8033 = 5568/ln 2, erreur comme ChronoModel
//   archéomag    VGP(lat; lon; D; I [; α95]) pôle géomagnétique virtuel (lat, lon, dp, dm) ; VGPtoDI(latP; lonP; lat; lon)
//                ReducVGP(lat; lon; D; I; latRef; lonRef) réduction de D et I par le VGP ; IGAD(lat) inclinaison du
//                dipôle axial centré ; ReducGAD(I; lat; latRef) réduction de I par le GAD ; VADM(F [; σF]; lat),
//                VDM(F [; σF]; I) en 10²² A·m² ; VADMtoF(m; lat) ; ReducVADM(F; lat; latRef) réduction de F.
//                Réductions sans latRef (lonRef) : site de référence Paris, 48.856614° N, 2.3522219° E.
//                Latitudes nord et longitudes est positives, angles en degrés, F en µT.
//   angles       DMS(d [; m [; s [; signe]]]) degrés, minutes, secondes → degrés décimaux ; DDtoDMS(x) l'inverse (d, m, s affichés) ;
//                rad(x) degrés → radians, deg(x) radians → degrés (« 45° en radians », « 1,2 rad en degrés ») ;
//                notation écrite « 48° 06′ 51″ N », « W 00° 05' 52'' » comprise directement (S, W, O = négatif).
//   plusieurs résultats : la valeur principale sert dans le calcul ; les autres sont affichées et, si le résultat est
//                affecté (« p = VGP(…) »), gardées dans des variables p_lon, p_dp… (voir Line::parts).
//   incertitudes 2500 ± 30, 2500 +- 30 ou 2500 +/- 30 : l'erreur suit les calculs au premier ordre, ERREURS SUPPOSÉES
//                INDÉPENDANTES (σ² = Σ (∂f/∂xᵢ σᵢ)² ; a − a donne 0 ± σ√2). « ± » a la priorité de + et − : 2*310 ± 50 = 620 ± 50,
//                2*(310 ± 50) = 620 ± 100. val(x), err(x) : valeur et erreur.
//   statistiques moyenne mediane ecart_type somme (mean median sd sum) sur une liste ; moy_ponderee (wmean) :
//                moyenne pondérée par 1/σ² et test du χ² de Ward et Wilson (1978) au seuil de 5 %.
//   séparateurs  une instruction par ligne ou séparées par « ; » ; arguments d'une fonction séparés par « ; » ou « , »
//   tableaux     (30/11/2026) liste [1; 2; 3] (ou [1, 2, 3]) ; matrice [1 2; 3 4] (éléments séparés par des espaces, lignes
//                par « ; ») ou [[1; 2]; [3; 4]] (une liste par ligne). Même règle que les arguments : s'il y a un « ; », la
//                virgule est décimale ([1,5; 2,5]). Une liste est une ligne ; elle est prise en colonne si le produit l'exige.
//                + − entre tableaux de même taille ; * produit matriciel (ou par un nombre) ; / par un nombre ; A^n (n entier,
//                −1 = inverse). Fonctions : transpose inv det trace identite(n) zeros(l; c) diag seq(début; fin [; pas])
//                longueur taille elt(A; i [; j]) ligne(A; i) colonne(A; j) produit_matrices somme_matrices
//                valeurs_propres vecteurs_propres (symétrique : Jacobi ; sinon Hessenberg + QR, valeurs complexes signalées).
//                Les statistiques (moyenne, somme, min…) prennent les éléments d'un tableau ; sqrt, ln, ADtoBP… s'appliquent
//                à chaque élément.
//   graphiques   (30/11/2026) dans le panneau de graphiques : hist(x [; classes [; min; max]]) (classes 0 ou absentes :
//                Freedman–Diaconis, sinon Sturges) ; arguments nommés (01/12/2026) : hist(x; h = largeur), hist(x; n = classes),
//                min = …, max = … (seule fonction qui accepte « nom = valeur » dans ses arguments) ; courbe(x; y [; ey]) ou courbe(x; y; ex; ey) : trait et points, barres
//                d'erreur (nombre ou liste, 0 pour aucune) ; nuage(…) : mêmes arguments, points seuls ; boxplot(a [; b…]) :
//                une boîte par liste (quartiles de type 7, comme R ; moustaches à 1,5 × l'écart interquartile).
#pragma once

#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

namespace seldon {

class Calculator {
public:
    // Valeur et incertitude (1σ, 0 = exacte), ou tableau (rows × cols, éléments ligne par ligne dans m, sans incertitude).
    struct Value {
        double v = 0.0;
        double e = 0.0;
        QVector<double> m;
        int rows = 0, cols = 0;
        // Scalaire « Value{ v, e } » : constructeur explicite (plus d'initialisation partielle d'agrégat, avertissement
        // -Wmissing-field-initializers) ; explicit : pas de conversion implicite d'un double.
        Value() = default;
        explicit Value(double val, double err = 0.0) : v(val), e(err) {}
        bool isMat() const { return rows > 0; }
    };

    struct Line {
        QString expr;          // instruction telle qu'écrite
        bool    ok = false;
        double  value = 0.0;
        double  uncertainty = 0.0;   // 1σ propagée (0 = valeur exacte)
        QString variable;      // nom affecté (« a = … »), vide sinon
        QString error;         // en français si !ok
        bool    syntax = false; // erreur de syntaxe ou nom inconnu (le texte n'est pas un calcul)
        // Fonction à plusieurs résultats (dernier appel de l'instruction) : (nom, valeur), le premier est la valeur
        // principale ; `details` les présente (« F14C = 0,73255 ± 0,00273 »).
        QVector<QPair<QString, double>> parts;
        QString details;
        // Résultat tableau (liste ou matrice) : éléments ligne par ligne ; rows = 0 pour un nombre.
        QVector<double> matrix;
        int rows = 0, cols = 0;
        bool isMatrix() const { return rows > 0; }
        // Graphique demandé (hist, courbe, nuage, boxplot) : JSON d'un bloc plot pour le panneau de graphiques (vide sinon).
        QJsonObject plot;
    };

    // Le texte entier est-il un calcul ? (éventuellement précédé de « calcule », « combien font », « que vaut »… et suivi
    // de « = » ou « ? »). Faux pour une datation (« 3560 +- 20 BP »), une phrase, un nombre seul.
    bool isCalculation(const QString& text) const;

    // Calcul écrit en mots, traduit en formule (16/11/2026, prompt réel « calcuk racine carré de 36 », parti au modèle de
    // langage) : « racine carrée de 36 » → sqrt(36), « 3 au carré », « 2 puissance 10 », « logarithme de 100 »,
    // « exponentielle de 2 », « valeur absolue de -3 », « sinus de 30 », « 12 fois 4 », « 10 divisé par 4 »… Mot de
    // commande tolérant à une faute de frappe (« calcuk », « calcl »). Vide si rien n'est traduit ; l'appelant vérifie
    // ensuite avec isCalculation que le résultat est bien un calcul complet (rien d'autre dans la phrase).
    static QString fromWords(const QString& text);

    // Évalue chaque instruction (lignes ou « ; »). Les variables et `ans` sont mis à jour.
    QVector<Line> evaluate(const QString& text);

    void reset() { vars_.clear(); ans_ = Value{}; hasAns_ = false; }
    const QHash<QString, Value>& variables() const { return vars_; }

    // Nombre affiché : 12 chiffres significatifs au plus, virgule décimale, sans zéros inutiles.
    static QString format(double v);
    // Incertitude à 2 chiffres significatifs ; valeur ± incertitude arrondies à la même décimale (« 620 ± 100 »).
    static QString formatErr(double e);
    static QString formatValue(double v, double e);
    // Tableau en texte, relisible par la calculatrice : « [1; 2,5; 3] », « [[1; 2]; [3; 4]] ».
    static QString formatMatrix(const QVector<double>& m, int rows, int cols);
    // Tableau en HTML (fiche de résultat).
    static QString matrixHtml(const QVector<double>& m, int rows, int cols);
    // Résultat d'une ligne en texte : nombre ± erreur, ou tableau.
    static QString shownResult(const Line& l);
    // Noms des fonctions reconnues (minuscules).
    static QStringList functionNames();

private:
    struct Eval;                                   // analyseur (descente récursive)
    static QStringList splitStatements(const QString& text);
    static QString stripPrompt(const QString& text);

    QHash<QString, Value> vars_;
    Value  ans_;
    bool   hasAns_ = false;
};

} // namespace seldon
