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

#include "RouteDetectors.h"

#include "DecisionTree.h"
#include "Geocoder.h"
#include "Stratigraphy.h"
#include "../methods/common/MethodRunner.h"

#include <algorithm>

namespace seldon {
namespace decision {

namespace {
QString allText(const Context& c) { return c.earlier.join(QLatin1Char('\n')) + QLatin1Char('\n') + c.question; }
QStringList allTexts(const Context& c) { return c.earlier + QStringList{ c.question }; }
// Courbe âge-profondeur : demandée dans le texte, ou choisie plus haut dans l'arbre.
bool ageDepth(const Context& c)
{
    return MethodRunner::isAgeDepthRequest(c.keyed) || c.passedBy(QStringLiteral("modele_type_courbe"), QStringLiteral("profondeur"));
}
} // namespace

void registerBuiltinDetectors()
{
    static bool done = false;
    if (done) return;
    done = true;

    registerPredicate(QStringLiteral("toujours"), [](const Context&) { return true; });

    // --- Intention (aiguillage en ombre : chemin calculé et exporté, sans effet sur la réponse) ---
    registerPredicate(QStringLiteral("demande_modele"), [](const Context& c) { return MethodRunner::isModelRequest(c.keyed); });
    registerPredicate(QStringLiteral("question_aide"), [](const Context& c) {
        return !c.has(QStringLiteral("piece_jointe")) && MethodRunner::asksHowTo(c.keyed);
    });
    // « Coordonnées de Bibracte » (hors archéomagnétisme, où le lieu sert au calcul) : fiche OpenStreetMap de SeldonH.
    registerPredicate(QStringLiteral("lieu_demande"), [](const Context& c) {
        return !c.has(QStringLiteral("piece_jointe")) && !geo::amContext(c.question) && !geo::placeAsked(c.question).isEmpty();
    });
    registerPredicate(QStringLiteral("question_resultats"), [](const Context& c) { return c.has(QStringLiteral("question_resultats")); });
    registerPredicate(QStringLiteral("liste_courbes"), [](const Context& c) {
        return !c.has(QStringLiteral("piece_jointe")) && MethodRunner::asksCurveList(c.keyed);
    });
    registerPredicate(QStringLiteral("relation_dates"), [](const Context& c) {
        return MethodRunner::asksOrder(c.keyed) || MethodRunner::asksRelation(c.keyed);
    });
    registerPredicate(QStringLiteral("evenement_ou_combinaison"), [](const Context& c) {
        return MethodRunner::asksEvent(c.keyed) || MethodRunner::asksCombine(c.keyed);
    });
    registerPredicate(QStringLiteral("methode_citee"), [](const Context& c) { return !MethodRunner::datingMethodsIn(c.keyed).isEmpty(); });
    registerPredicate(QStringLiteral("tableau_courant"), [](const Context& c) { return c.has(QStringLiteral("tableau")); });

    // Méthode de datation : une seule méthode citée. « gauss » couvre gaussienne, uniforme et TPQ : le modèle tranche.
    registerValue(QStringLiteral("methode_citee"), [](const Context& c) -> QString {
        const QStringList m = MethodRunner::datingMethodsIn(c.keyed);
        if (m.size() != 1) return QString();
        static const QHash<QString, QString> map = {
            { "c14", "c14" }, { "f14c", "f14c" }, { "tl", "luminescence" }, { "am", "archeomagnetisme" }, { "density", "tabulee" } };
        return map.value(m.first());
    });
    registerPredicate(QStringLiteral("traces_jointes"), [](const Context& c) { return c.has(QStringLiteral("traces")); });
    registerPredicate(QStringLiteral("combinaison"), [](const Context& c) { return MethodRunner::asksCombine(c.keyed); });
    registerPredicate(QStringLiteral("evenement"), [](const Context& c) { return MethodRunner::asksEvent(c.keyed); });
    registerPredicate(QStringLiteral("courbes_chronomodel_jointes"), [](const Context& c) { return c.has(QStringLiteral("courbes_chronomodel")); });
    registerPredicate(QStringLiteral("journaux_joints"), [](const Context& c) { return c.has(QStringLiteral("resultats")); });

    // --- Construire un modèle (branche exécutée) : mêmes règles qu'avant dans MainWindow::treeDetector ---
    registerPredicate(QStringLiteral("age_profondeur"), [](const Context& c) { return MethodRunner::isAgeDepthRequest(c.keyed); });
    registerPredicate(QStringLiteral("courbe_demandee"), [](const Context& c) { return requestsCurveModel(c.question); });
    // Aucun mot de courbe dans la conversation (ni courbe, ni grandeur, ni profondeur…) : modèle d'Events, sans demander au
    // modèle de langage (une question de moins en local). Avec un mot de courbe, le modèle de langage tranche.
    registerPredicate(QStringLiteral("aucun_mot_de_courbe"), [](const Context& c) { return !mentionsCurve(allText(c)); });
    // Grandeurs écrites (« I = 39 », « (I, D, F) », « univariée ») : type de courbe lu par SeldonH.
    registerValue(QStringLiteral("type_de_courbe"), [](const Context& c) { return curveTypeFromText(c.question); });
    registerPredicate(QStringLiteral("ordre_ecrit"), [](const Context& c) { return !strat::relationsFromTexts(allTexts(c)).isEmpty(); });
    // Courbe âge-profondeur : par nature une stratigraphie (Philippe, 12/11/2026 ; prompt « Teilleul 2 »). Ordre écrit :
    // « oui » ; sinon SeldonH le demande à l'utilisateur (« ? »), pas au modèle de langage.
    registerPredicate(QStringLiteral("age_profondeur_superposition"), [](const Context& c) {
        if (!ageDepth(c)) return false;
        const QStringList t = allTexts(c);
        return std::any_of(t.cbegin(), t.cend(), [](const QString& x) { return strat::superpositionStated(x); });
    });
    registerPredicate(QStringLiteral("age_profondeur_sans_ordre"), [](const Context& c) { return ageDepth(c); });
    // « Il n'y a ni phase ni ordre stratigraphique » : non, sans le demander au modèle de langage.
    registerPredicate(QStringLiteral("strati_niee"), [](const Context& c) { return deniesStratigraphy(c.question); });
}

} // namespace decision
} // namespace seldon
