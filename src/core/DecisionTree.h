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

// Arbre de décision (12/11/2026) : au lieu de laisser le modèle de langage choisir librement un outil, SeldonH lui pose des
// questions FERMÉES, une par nœud (« Que demande l'utilisateur ? », « Le modèle décrit-il une courbe ? »…). Chaque choix
// mène à un autre nœud ou à une feuille : outils, fiches de compétences, action de SeldonH. L'arbre est un fichier de
// données intégré (resources/decision/arbre.json), lu ici et vérifié : structure, outils et fiches existants, et chaque
// outil de calcul branché à au moins une feuille. En local, la réponse est forcée par une grammaire GBNF ; en distant, elle
// est lue dans le texte (`parseAnswer`). QtCore seul, sans modèle de langage : testable.

#ifndef SELDON_DECISIONTREE_H
#define SELDON_DECISIONTREE_H

#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QSet>
#include <QVector>

#include <functional>
#include <vector>

namespace seldon {
namespace decision {

struct Leaf {
    QStringList tools;       // outils de calcul (noms de tools::all())
    QStringList skills;      // fiches de compétences (identifiants)
    QString     action;      // action de SeldonH : modele, journal, aide, libre… (vide : outils seuls)
    QJsonObject params;      // autres clés de la feuille (« courbe », « strati »…)
};

struct Choice {
    QString id;              // minuscules ASCII : ce que le modèle répond
    QString label;           // ce que le modèle et l'utilisateur lisent
    QString next;            // nœud suivant, ou vide pour une feuille
    Leaf    leaf;
    Leaf    adds;            // « ajoute » : fiches et paramètres apportés en chemin (type de courbe avant « stratigraphie ? »)
    bool isLeaf() const { return next.isEmpty(); }
};

// Règle de détection (clé « detecteurs » d'un nœud, 02/12/2026) : SeldonH répond lui-même au nœud quand un détecteur est
// sûr, sans poser la question au modèle de langage. Les règles sont essayées dans l'ordre ; la première qui répond l'emporte.
//   { "si": "<prédicat>", "choix": "<id>" }   le prédicat est vrai → ce choix (« ? » : SeldonH demande à l'utilisateur) ;
//   { "valeur": "<détecteur>" }               le détecteur rend lui-même l'identifiant du choix (vide : règle suivante).
struct Rule {
    QString predicate;       // nom d'un prédicat enregistré (registerPredicate), ou vide
    QString value;           // nom d'un détecteur de valeur enregistré (registerValue), ou vide
    QString choice;          // choix rendu quand le prédicat est vrai
};

struct Node {
    QString id;
    QVector<Rule> rules;     // détecteurs de SeldonH, essayés avant la question au modèle de langage
    QString title;           // titre court montré à l'utilisateur (« courbe », « stratigraphie »)
    QString question;
    QVector<Choice> choices;
    const Choice* choice(const QString& id) const;
};

class Tree {
public:
    // Lit le JSON ; faux (et `error`) si le fichier est illisible ou mal formé (la cohérence est vérifiée par validate()).
    bool load(const QByteArray& json, QString* error = nullptr);
    // Arbre intégré à l'application (:/decision/arbre.json), lu une fois.
    static const Tree& builtin();

    QString root() const { return root_; }
    const Node* node(const QString& id) const;
    QStringList nodeIds() const { return order_; }

    // Problèmes de cohérence (vide = arbre valide) : racine, suites inexistantes, nœuds inaccessibles, cycles, identifiants
    // de choix invalides ou en double, choix sans suite ni feuille, outils ou fiches inconnus (si les listes sont données).
    QStringList validate(const QStringList& knownTools = {}, const QStringList& knownSkills = {}) const;
    // Outils de `tools` qui ne sont dans aucune feuille.
    QStringList uncoveredTools(const QStringList& tools) const;
    // Chemins (suite d'identifiants « nœud=choix ») qui mènent à une feuille contenant l'outil ; vide s'il n'y en a pas.
    QStringList pathsTo(const QString& tool) const;

private:
    QString root_;
    QHash<QString, Node> nodes_;
    QStringList order_;
};

// --- Détecteurs (02/12/2026) -------------------------------------------------------------------------------------------
// Ce que SeldonH sait de la question au moment de l'aiguillage. Les détecteurs sont enregistrés par nom (voir
// RouteDetectors.cpp) et cités par l'arbre : la logique reste dans le code, l'arbre dit seulement où l'appliquer.
struct Context {
    QString     question;    // dernière question, telle que tapée
    QString     keyed;       // la même, ramenée au français par le lexique (mots-clés des détecteurs)
    QStringList earlier;     // questions précédentes de la conversation (plus ancienne d'abord)
    QVector<QPair<QString, QString>> path;   // chemin déjà parcouru (nœud, choix)
    QSet<QString> state;     // état de SeldonH : « traces », « resultats », « question_resultats », « tableau »,
                             // « courbes_chronomodel », « piece_jointe », « modele_existant »
    bool has(const QString& s) const { return state.contains(s); }
    bool passedBy(const QString& node, const QString& choice) const;
};
using Predicate = std::function<bool(const Context&)>;
using ValueDetector = std::function<QString(const Context&)>;
void registerPredicate(const QString& name, Predicate p);
void registerValue(const QString& name, ValueDetector d);
QStringList registeredDetectors();           // noms des prédicats et détecteurs de valeur connus
// Réponse de SeldonH à un nœud : identifiant de choix, « ? » (à demander à l'utilisateur), ou vide (le modèle de langage
// tranche). Un détecteur inconnu est ignoré (signalé par validateDetectors).
QString detect(const Node& n, const Context& c);
// Problèmes des règles : détecteur inconnu, choix inexistant, règle sans « si » ni « valeur ».
QStringList validateDetectors(const Tree& t);

// Parcours par les seuls détecteurs, depuis `start` (racine par défaut) : s'arrête à une feuille, à un nœud où aucun
// détecteur ne répond (`stoppedAt`), ou à « ? ». Sert à l'aiguillage « en ombre » : le chemin que prendrait l'arbre est
// calculé pour chaque question et gardé dans l'export du prompt, sans rien changer à la réponse.
struct Walk {
    QVector<QPair<QString, QString>> path;
    QString stoppedAt;       // nœud sans réponse sûre (vide : feuille atteinte)
    bool    askUser = false; // arrêt sur « ? »
    Leaf    leaf;            // cumul du chemin (accumulate)
    QJsonObject toJson() const;
};
Walk walk(const Tree& t, const Context& c, const QString& start = QString());

// Ce qu'apporte un chemin (couples nœud, choix, de la racine à la feuille) : fiches, outils et paramètres des « ajoute »
// rencontrés, puis ceux de la feuille (une clé de la feuille l'emporte) ; action de la feuille. Fiches sans doublon.
Leaf accumulate(const Tree& t, const QVector<QPair<QString, QString>>& path);

// Le texte parle d'une courbe (mode courbe de ChronoModel) : courbe, inclinaison, déclinaison, intensité, profondeur,
// carotte, spline, variation séculaire, uni-/bi-/trivariée… Sert à ne PAS répondre « courbe : non » à la place du modèle.
bool mentionsCurve(const QString& text);
// Demande explicite d'un modèle en mode courbe (« mode courbe », « courbe vectorielle », « courbe de variation séculaire »…) :
// SeldonH répond « courbe : oui » lui-même.
bool requestsCurveModel(const QString& text);
// Type de courbe lu dans le texte (choix du nœud « modele_type_courbe ») : grandeurs archéomagnétiques citées (« I = 39 »,
// « (I, D, F) », inclinaison, déclinaison, intensité, « courbe vectorielle ») → inc_dec_int, inc_dec, inc_int,
// inclinaison, declinaison, intensite ; sinon « univariée / bivariée / trivariée ». Vide si rien de sûr.
QString curveTypeFromText(const QString& text);
// Le texte dit qu'il n'y a pas d'ordre stratigraphique (« ni phase ni ordre stratigraphique », « sans stratigraphie »).
bool deniesStratigraphy(const QString& text);

// Grammaire GBNF d'un nœud : la réponse est exactement l'un des identifiants de choix.
QString grammarFor(const Node& n);
// Message pour le modèle de langage : la question de l'utilisateur, puis la question du nœud et ses choix (identifiant :
// libellé), avec la consigne de répondre par un seul identifiant.
QString promptFor(const Node& n, const QString& userQuestion);
// Identifiant de choix lu dans une réponse libre (modèle distant, ou local sans grammaire) : réponse exacte (guillemets,
// gras, point final tolérés), sinon un seul identifiant présent comme mot ; vide si rien ou plusieurs. Le raisonnement
// (<think>…</think>) est ignoré ; non refermé (réponse coupée), la réponse est vide.
QString parseAnswer(const Node& n, const QString& answer);

// Doute du modèle de langage (09/12/2026) : probabilités des choix d'un nœud (notation du modèle local, somme 1).
// Vrai si le choix le plus probable est sous le seuil (en %) ; seuil 0 : jamais de doute ; probabilités absentes ou
// incohérentes (nombre différent des choix) : pas de doute, la réponse lue suit le chemin habituel.
bool inDoubt(const Node& n, const std::vector<double>& probs, int thresholdPercent);
// Rangs des choix, du plus probable au moins probable (ordre de l'arbre à égalité).
std::vector<int> byProbability(const std::vector<double>& probs);

} // namespace decision
} // namespace seldon

#endif
