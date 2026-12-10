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


// ScriptRunner (27/11/2026) : exécution des petits programmes JavaScript écrits par le modèle de langage pour mettre en
// forme, convertir, filtrer, trier ou calculer sur un tableau (ou une liste de valeurs) donné par l'utilisateur.
//
// Principe de SeldonH : aucun nombre ne vient du modèle. Le modèle écrit le programme, SeldonH l'exécute et affiche le
// résultat ; les valeurs viennent donc de l'exécution, comme pour la calculatrice.
//
// Moteur : QJSEngine (module QtQml), intégré à l'application, sans Python ni compilateur à installer. Le programme est
// isolé : ni fichiers, ni réseau, ni processus (aucune extension installée) ; il ne voit que ce que SeldonH lui donne :
//   table      : tableau courant { title, headers, columns, rows:[{colonne: valeur}], cells:[[texte]] } (ou null).
//                Nombres lus avec la virgule ou le point décimal ; « NA », « NaN » et cases vides → null ; en-têtes
//                en double rendus uniques (« dec », « dec_2 »…).
//   print(…)   : texte affiché.
//   show(x[, en-têtes]) : tableau affiché (liste d'objets, ou liste de listes avec les en-têtes) ; une valeur simple
//                est écrite comme print.
//   seldon.calc("ReducGAD(57.8; 47.4; 46.8)")  calculatrice de SeldonH (mêmes fonctions) ;
//   seldon.fisher(inc[], dec[])                moyenne de Fisher (n, inc, dec, R, k, a95 en degrés) ;
//   seldon.stats(valeurs[])                    n, somme, moyenne, écart-type (n − 1), médiane, min, max ;
//   seldon.seed(n), seldon.random(), seldon.normal(m, s) : tirages reproductibles (Math.random est remplacé, graine 1).
//   seldon.hist(valeurs[, {n, h, min, max, titre, x}]), seldon.courbe(x[], y[][, ey[]][, options]),
//   seldon.nuage(x[], y[][, options]), seldon.boxplot([liste, …][, options]) (02/12/2026) : graphiques de la
//                calculatrice, tracés dans le panneau de graphiques (prompt réel du 01/12/2026 : « fait l'histogramme » des
//                Fa d'un tableau collé ; sans ces fonctions, le modèle inventait un bloc calcul « plot » refusé).
// Délai maximal (5 s par défaut) : le programme est interrompu. QtCore + QtQml seulement : testable.
#pragma once

#include <QString>
#include <QStringList>
#include <QJsonObject>
#include <QVector>

#include "../methods/common/MethodRunner.h"

namespace seldon {
namespace script {

struct Input {
    QString              title;        // « tableau collé », nom du fichier
    QStringList          headers;      // en-têtes tels qu'écrits
    QVector<QStringList> rows;         // lignes de données
    bool isValid() const { return !headers.isEmpty(); }
};

struct Grid {
    QStringList          headers;
    QVector<QStringList> rows;
};

struct Output {
    bool                 ok = false;
    QString              error;        // erreur de syntaxe ou d'exécution (avec la ligne), délai dépassé…
    QString              text;         // print()
    QVector<Grid>        tables;       // show() : tableaux résultats, dans l'ordre
    QVector<QJsonObject> plots;        // seldon.hist, courbe, nuage, boxplot (et seldon.calc("hist(…)")) : panneau de graphiques
    bool                 truncated = false;   // texte ou tableau tronqué (limites de taille)
    int                  ms = 0;       // durée d'exécution
};

// Données du programme : tableau collé ou joint, gardé pour la conversation. Sans données propres, le tableau courant des
// datations (datatable::current) est utilisé.
void setInput(const Input& in);
void clearInput();
bool hasInput();          // données propres, ou tableau de datations courant
bool hasOwnInput();       // données propres (tableau collé ou joint qui n'est pas un tableau de datations)
Input currentInput();
// Résumé pour le modèle de langage : noms des colonnes dans « table » (uniques), nombre de lignes, premières lignes.
QString digest(const Input& in, int budget);

// En-têtes → clés uniques (« dec », « dec_2 »…), communes à JavaScript (table.rows) et R (colonnes du data.frame).
QStringList columnKeys(const QStringList& headers);
// Case → texte pour R : nombre au point décimal, TRUE/FALSE, vide pour NA / case vide, guillemets retirés.
QString plainCell(const QString& cell);

// Grille (première ligne = en-têtes) → données.
Input inputFromGrid(const QVector<QStringList>& grid, const QString& title);

// Exécute le programme. `in` : données (nullptr = currentInput()).
Output run(const QString& code, const Input* in = nullptr, int timeoutMs = 5000);

// Demande {"method":"script" | "r","code":"…"} → fiche (résultats, export CSV, programme exécuté) et texte pour le modèle.
RunOutcome outcome(const QJsonObject& request, DateFormat fmt = DateFormat::BcAd);

// Programme dans une fiche (30/11/2026) : repère invisible <!--seldon-code:base64-->, lu par ChatView pour l'afficher replié,
// puis en blanc sur noir, avec « Copier » et « Réexécuter ».
QString codeMarker(const QString& code, const QString& lang = QString());   // lang : "javascript" (défaut) ou "r"
QStringList codesIn(const QString& html);           // programmes des repères d'une fiche, dans l'ordre
QStringList codeLanguagesIn(const QString& html);   // leurs langages ("javascript", "r"), dans le même ordre
QString codeBlockHtml(const QString& code);         // bloc blanc sur noir, police à chasse fixe
// Réexécution : le programme écrit dans la question entre ```javascript (ou ```js, ```script ; ```r pour R) et ``` est exécuté par SeldonH
// sans modèle de langage. Les balises sont obligatoires (comme un « chunk » de R Markdown) : du code nu n'est pas exécuté.
QString scriptQuestion(const QString& code, const QString& lang = QStringLiteral("javascript"));
QVector<QJsonObject> scriptsInQuestion(const QString& question);

// Gestionnaire branché sur MethodRunner (MethodRunner::setScriptHandler), appelé par MainWindow et les tests.
void install();

// Mise en forme directe, sans modèle de langage : « mets en forme ce tableau » (et variantes fr/en) avec un tableau.
bool asksLayout(const QString& question);
// Fiche « tableau mis en forme » : tableau HTML et lien d'export CSV.
QString layoutHtml(const Input& in, int maxRows = 500);

} // namespace script
} // namespace seldon
