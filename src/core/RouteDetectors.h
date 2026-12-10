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

// Détecteurs de l'arbre de décision (02/12/2026) : les prédicats et détecteurs de valeur que arbre.json cite par leur nom
// (clé « detecteurs » des nœuds). Ils s'appuient sur les détecteurs de mots de SeldonH (MethodRunner, Stratigraphy,
// DecisionTree). Un nouveau détecteur s'écrit ici, puis se cite dans l'arbre ; le test decisionTree vérifie que chaque nom
// cité existe et que chaque choix rendu est un choix du nœud.
#ifndef SELDON_ROUTEDETECTORS_H
#define SELDON_ROUTEDETECTORS_H

namespace seldon {
namespace decision {

// Enregistre les détecteurs intégrés (une seule fois ; appels suivants sans effet).
void registerBuiltinDetectors();

} // namespace decision
} // namespace seldon

#endif
