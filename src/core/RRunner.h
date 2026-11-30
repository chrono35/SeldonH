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


// RRunner (30/11/2026) : exécution de programmes R par Rscript, externe (R n'est pas fourni avec SeldonH). Utilisé pour les
// blocs ```r écrits par l'utilisateur dans sa question, ou par le modèle (outil executer_r, bloc ```r), avec confirmation.
//
// Déroulement : dossier temporaire ; tableau gardé par SeldonH écrit en table.tsv (nombres au point décimal, VRAI/FAUX →
// TRUE/FALSE, cases vides et NA → NA, en-têtes uniques comme pour JavaScript) ; prélude R qui le lit dans le data.frame
// `table`, définit seldon_show(df) (tableau affiché, avec export CSV) et dirige chaque graphique vers un fichier SVG (PNG si
// R n'a pas cairo) ; programme exécuté par source(print.eval = TRUE) : les objets ggplot2 visibles sont tracés. Sortie
// standard = texte ; erreur standard = message d'erreur (code de sortie non nul) ou avertissements.
// R n'est PAS isolé : il a accès aux fichiers de l'utilisateur. D'où la confirmation pour un programme écrit par le modèle.
#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <functional>

#include "ScriptRunner.h"

class QProcess;

namespace seldon {
namespace rscript {

// Rscript à utiliser : `configured` s'il est exécutable, sinon recherche (PATH, R.framework, C:\Program Files\R\R-*\bin,
// /usr/bin, /usr/local/bin, /opt/homebrew/bin). Vide si introuvable.
QString locate(const QString& configured);

struct Options {
    QString rscript;          // chemin trouvé par locate() (vide : R indisponible)
    int     timeoutSec = 60;
};
void setOptions(const Options& o);
Options options();

struct Figure {
    QByteArray data;
    bool       svg = true;
    QString    name;          // nom du fichier produit
};

struct Output {
    bool                   ok = false;
    bool                   cancelled = false;   // arrêté par l'utilisateur
    bool                   timedOut = false;
    QString                error;               // R introuvable, erreur du programme (fin de l'erreur standard)…
    QString                text;                // sortie standard (cat, print, objets affichés)
    QString                warnings;            // erreur standard d'un programme réussi (avertissements)
    QVector<script::Grid>  tables;              // seldon_show()
    QVector<Figure>        figures;             // graphiques, dans l'ordre
    bool                   truncated = false;
    int                    ms = 0;
};

// Exécute le programme. `in` : données (nullptr = script::currentInput()).
Output run(const QString& code, const script::Input* in = nullptr, const Options* opts = nullptr);

// Prélude R (lecture du tableau, seldon_show, périphérique graphique) pour le dossier `dir` (séparateurs « / »).
QString prelude(const QString& dir, bool hasTable);

// Attente de la fin de Rscript : l'interface montre une fenêtre « Exécution du programme R… » avec « Arrêter » (vrai si
// l'utilisateur a arrêté). Sans attente installée (tests), une boucle d'événements attend la fin ou le délai.
void setWaitHandler(std::function<bool(QProcess*)> wait);
// Confirmation avant d'exécuter un programme R écrit par le modèle (vrai : exécuter). Sans confirmation installée : refus.
void setConfirmHandler(std::function<bool(const QString& code)> confirm);
bool confirm(const QString& code);

// Programme de l'utilisateur (bloc ```r de sa question) : exécuté sans confirmation pendant la vie de l'objet.
class TrustUser {
public:
    TrustUser();
    ~TrustUser();
    static bool active();
};

} // namespace rscript
} // namespace seldon
