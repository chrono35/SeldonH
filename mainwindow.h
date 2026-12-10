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

#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QMainWindow>
#include <QString>
#include <QStringList>
#include <QVector>

#include <QPointer>

#include "src/core/AppSettings.h"
#include "src/core/Calculator.h"
#include "src/core/ChronoResults.h"
#include "src/core/ConversationStore.h"
#include "src/core/Report.h"
#include "src/core/Suggestions.h"
#include "src/core/Geocoder.h"
#include "src/core/StaticMap.h"
#include "src/llm/LlmEngine.h"
#include "src/llm/RemoteApi.h"
#include "src/llm/ToolsProbe.h"
#include "src/methods/common/DateFormat.h"
#include "src/skills/Lexicon.h"
#include "src/skills/SkillManager.h"

class QAction;
class QLabel;
class QNetworkAccessManager;
class QProgressBar;
class QPushButton;
class QSplitter;
class QThread;
class QToolButton;

namespace seldon {
class RemoteEngine;
struct RunOutcome;
class ChatView;
class FigurePanel;
class ChrSceneWidget;
class HelpView;
class HistoryPanel;
class CollapseStrip;
class InputEdit;
}

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

signals:
    // Appels vers le thread du moteur (liaisons en file d'attente).
    void requestLoad(const QString& path, int nCtx, int nThreads, int nGpuLayers);
    void requestGenerate(const QVector<seldon::ChatMessage>& chat, const seldon::SamplingParams& sp);
    void requestReset();
    void requestRemoteGenerate(const QVector<seldon::ChatMessage>& chat, const seldon::SamplingParams& sp);

private slots:
    void sendMessage();
    void stopGeneration();
    void newConversation();
    void chooseModel();
    void openPreferences();
    void attachFile();
    void clearAttachment();
    void saveTranscript();
    void saveReport();                                   // rapport de synthèse de la conversation (.txt ou .docx)
    void openSkillsFolder();
    void openModelsFolder();
    void reloadSkills();
    void openCurvesFolder();
    void reloadCurves();
    void showCurves();
    void saveDensityFile(const QUrl& url);
    QVector<QJsonObject> lastDatingRequests() const;
    QVector<QJsonObject> recentDatings() const;              // datations des dernières questions, de la plus ancienne à la plus récente
    void showAbout();
    void showHelp();
    void openHelpInBrowser();
    void insertExample(const QString& text);

    void onModelLoaded(const QString& description, int ctx);
    void onModelFailed(const QString& error);
    void onToken(const QString& piece);
    void onFinished(const seldon::GenStats& st);
    void onFailed(const QString& error);
    void onLink(const QUrl& url);
    void onToolCalls(const QVector<seldon::ToolCall>& calls, const QString& text, const seldon::GenStats& st);

    // Historique des conversations (volet de droite)
    void saveCurrent();                         // enregistre la conversation affichée (si l'historique est activé)
    void openConversation(const QString& id);
    void deleteConversation(const QString& id);
    void renameConversation(const QString& id = QString());   // vide : conversation affichée
    void deleteAllConversations();
    void setHistoryVisible(bool on);

private:
    struct Turn {
        QString     question;      // ce que voit l'utilisateur
        QString     modelUser;     // ce que voit le modèle (question + connaissances + pièce jointe)
        QString     answer;        // réponse finale (sans réflexion)
        QString     toolBlocks;    // appels d'outils natifs de ce tour, ré-écrits en blocs ```calcul pour l'historique
        QStringList skillIds;      // compétences injectées dans ce tour
        QStringList skillsDropped; // fiches pertinentes écartées faute de place (budget des compétences)
        int         view = -1;     // index de la bulle dans ChatView
        bool        synthetic = false;  // tour créé par l'application après un calcul (pas une question de l'utilisateur)
        bool        followUp = false;   // vrai : pas (ou plus) de calcul à relancer pour ce tour (déjà calculé par l'application, ou tour de suite)
        QString     thinking;           // réflexion affichée (gardée quand la réponse est continuée)
        int         truncation = 0;     // GenStats::Truncation de la dernière génération (réponse coupée : bouton « Continuer »)
        int         tokenLimit = 0;
        QString     truncationDetail;
        bool        drewModel = false;  // SeldonH a dessiné le modèle pour ce tour (bloc plot du modèle de langage ignoré)
        QJsonObject prompt;             // dernier prompt envoyé pour ce tour (voir promptSnapshot)
        bool        calcOnly = false;   // résultat de SeldonH affiché seul, sans réponse du modèle (lien « Demander un commentaire »)
        bool        help = false;       // question sur l'utilisation de SeldonH : réponse en phrases, sans code ni calcul
        QStringList suites;             // suites proposées sous la réponse (affichage seulement ; montrées sous la dernière réponse)
        bool        levelEstimate = false;  // relation entre niveaux du modèle calculée par SeldonH : pas de nouveau modèle
        QString     curveType;              // modèle en mode courbe (chemin de l'arbre) : vector, spherical, univariate…
        QJsonArray  scripts;                // programmes exécutés pendant ce tour : {code, origine, date, erreur} (export du prompt)
        bool        builtNow = false;       // prompt construit pendant cette session (non enregistré) : une relance peut le
                                            // renvoyer tel quel ; sinon la question est analysée de nouveau (relaunchTurn)
    };
    QVector<QJsonObject> turnRuns_;
    bool turnHasResults_ = false;       // journaux de ChronoModel joints à la question en cours     // demandes calculées par SeldonH pendant le tour en cours (pour les suites)
    void computeSuites();               // suites du dernier tour, d'après turnRuns_, le modèle préparé et les traces
    bool thinkingSupported() const;                         // le modèle chargé sait réfléchir (local, gabarit « enable_thinking »)
    void updateThinkButton();
    bool wantsCalcComment(const QString& question) const;   // réglage « Commentaire après un calcul » appliqué à la question
    bool helpTurn() const;
    QString curvesListHtml(QString* plain = nullptr) const;  // liste complète des courbes de référence (menu, question)                                  // la question en cours porte sur l'utilisation de SeldonH
    bool calcBlockAllowed() const;
    // Actions immédiates de sendMessage, sans modèle de langage (vrai : le tour est terminé).
    bool handleHelpCommand();
    void applyRetryCommand();
    bool handleCalculatorOnly();
    bool handleDrawRequest(bool* drawRequested);
    // Aiguillage en ombre : chemin de l'arbre complet par les seuls détecteurs, comparé aux fiches jointes (export du prompt).
    QJsonObject shadowRouteFor(const QString& q, const QString& qk, const QStringList& earlierQs, int resultsFocus,
                               bool modelFollowUp, const QList<seldon::SkillMatch>& matches) const;
    // Choix des fiches de compétences d'un tour (sorti de sendMessage, 02/12/2026).
    struct SkillPlan {
        QStringList pinned;              // fiches imposées
        QStringList exclude;             // fiches écartées de la sélection par mots-clés
        bool stratDating = false;        // dates reliées par la stratigraphie (réponse par un modèle ChronoModel)
        int  resultsFocus = 0;           // question sur les résultats de ChronoModel (chronoresults::focusOf)
        bool modelFollowUp = false;      // un modèle a déjà été produit dans la conversation
        bool helpQuestion = false;       // question sur l'utilisation de SeldonH
        QVector<QJsonObject> levelRel;   // relation entre niveaux du modèle de la conversation, calculée par SeldonH
        QStringList levelNames;
        bool levelPosterior = false;
    };
    SkillPlan planSkills(const QString& q, const QString& qk, const QString& earlier, const QStringList& earlierQs,
                         const QStringList& cited, bool modelRequest, bool tableOnly, bool treeUsed, const QString& turnCurve) const;
    bool startTree(const QString& q, const QString& qk, const QStringList& earlierQs);  // vrai : aiguillage lancé (réponse différée)
    void treeAskOrder();                                     // courbe âge-profondeur sans ordre écrit : question à l'utilisateur
    void treeStep();                                         // nœud courant : détecteur de SeldonH, sinon question au modèle
    // by : « SeldonH » (détecteur), « modele » (modèle de langage, prob = son pourcentage) ou « utilisateur ».
    bool treeApply(const QString& choice, const QString& by, double prob = -1);   // vrai : nœud suivant ; faux : feuille atteinte (treeFinish appelé)
    void treeAskChoice(const std::vector<double>& probs);    // le modèle hésite : la question du nœud est posée à l'utilisateur
    void treeChosen(const QString& node, const QString& choice);   // réponse cliquée par l'utilisateur : l'aiguillage reprend
    // Coordonnées des lieux par OpenStreetMap (09/12/2026)
    bool handleGeoRequest();                                 // « coordonnées de Bibracte » : fiche de SeldonH, sans modèle de langage
    bool startGeoSites(const QStringList& sites);            // archéomagnétisme : lieux cherchés avant la question au modèle
    void offerGeoContact(const QStringList& places);         // plus de 50 lieux à chercher : adresse e-mail proposée (facultatif)
    void onGeoFinished(const QHash<QString, QVector<seldon::geo::Place>>& results, const QStringList& errors);
    QString geoHtml(const QStringList& queries, const QHash<QString, QVector<seldon::geo::Place>>& results,
                    const QStringList& errors, bool forSite) const;
    void treeFinish(bool abort = false);                     // fin de l'aiguillage : sendMessage reprend (ou arrêt demandé)
    void onClassified(const seldon::GenStats& st, bool failed);
    QString treeDetector(const QString& node) const;         // réponse sûre de SeldonH à un nœud, sans le modèle (vide sinon)                          // un bloc calcul de la réponse en cours sera exécuté (boucle d'agent)
    void finishCalcOnly(const QString& shown = QString());  // termine le dernier tour sans génération (mode calculatrice)
    void applyROptions();                                        // Préférences → programmes R (Rscript, délai maximal)
    void applyRunExtras(const seldon::RunOutcome& out);           // modèle ChronoModel préparé par SeldonH (tableau) : dessiné, gardé
    bool saveChrSpec(const QJsonObject& spec);              // enregistre un modèle (spécification du bloc chronomodel) en .chr
    void saveTableCsv(const QUrl& url);                     // lien « Enregistrer ces lignes en CSV… »
    void requestComment(int turn);                          // « Demander un commentaire » sous un résultat affiché seul
    void editLastQuestion();                                // « ✎ Modifier » : la dernière question revient dans la zone de saisie
    QString modelLabel() const;
    QString calcRequestText() const;                        // note à la place d'une réponse réduite à une demande de calcul                             // libellé court du modèle qui répond (« qwen35 4B Q4_K_M (local) »)

    void buildUi();
    void buildMenus();
    void loadModel(const QString& path);
    void setBusy(bool generating);
    void updateControls();
    void showWelcome();
    void finishAssistantMessage(bool interrupted);
    // Modèle ChronoModel de la réponse : notes de SeldonH, vérification croisée, dessin des scènes, marche à suivre.
    void presentModel(Turn& t, const QStringList& notes, const QVector<seldon::suggest::ToDate>& toDate);
    // Mode courbe, recours (16/11/2026) : Events dont SeldonH n'a pas trouvé les mesures dans le texte → petit appel au
    // modèle de langage qui renvoie seulement {"Event":{"inc":…}} ; valeurs gardées si elles viennent du texte.
    bool startMeasureFill();
    void onMeasured(const seldon::GenStats& st, bool failed);
    int  recallFigure(const QJsonObject& plot);   // vignette dans le dialogue de la courbe ajoutée en dernier au panneau
    void showFigure(int id);                      // clic sur une vignette : onglet du panneau (recréé s'il a été fermé)
    void showFiguresPanel();                      // ouvre le panneau des graphiques (masqué, ou replié avec le séparateur)
    void continueAnswer(int turn);              // reprend une réponse coupée (limite de tokens, contexte, flux interrompu)
    QString truncationNotice(const Turn& t) const;
    void rememberChrDates(const QJsonObject& chr);
    static QString historyUser(const Turn& t);          // message d'un tour passé, sans ses fiches de connaissances
    static QString calcOnlyContext(const Turn& t);      // tour « calcul seul » mis en contexte du message suivant
    QString shownAnswer(const QString& answer) const;
    QString notRunNote() const;           // mention d'un bloc « calcul » qui ne sera pas exécuté (réponse de suite)   // bloc de modèle remplacé par un résumé (JSON seulement sur demande)
    bool modelExpected() const;                           // la conversation demande un modèle ChronoModel (bloc chronomodel admis)
    // Messages envoyés au modèle. `refs` (facultatif) : les mêmes messages sous forme compacte, pour l'instantané du prompt.
    QVector<seldon::ChatMessage> buildChat(QJsonArray* refs = nullptr) const;
    // Instantané de ce qui est envoyé au modèle : date, version, moteur, paramètres d'échantillonnage, messages (renvois).
    QJsonObject promptSnapshot(const QJsonArray& messages, const seldon::SamplingParams& sp) const;
    // Messages complets d'un instantané (renvois remplacés par le texte des tours).
    // forTurn : tour dont le prompt est exporté ; son message utilisateur est le texte complet envoyé (connaissances,
    // résumé du tableau), les tours précédents la version d'historique. -1 : le dernier tour.
    QJsonArray expandPromptMessages(const QJsonArray& messages, int forTurn = -1) const;
    void relaunchTurn(int turn);          // « ↻ Relancer » : redemande la question de ce tour, avec le même prompt
    void exportPrompt(int turn);          // « Exporter le prompt » : JSON (reproductibilité) ou Markdown (lecture)
    // Ce qu'a donné l'utilisateur dans la conversation : ses questions et le texte de ses fichiers joints (vérification
    // croisée d'un modèle écrit par le modèle de langage).
    QString userSourceText() const;
    // Provenance des nombres (src/core/Provenance.*) : l'IA sert d'intermédiaire, elle ne fournit aucune valeur elle-même.
    //  - calcSourceText : ce que l'utilisateur a donné (userSourceText, traduit par le lexique, + tableau courant) ;
    //  - receivedText   : tout ce que le modèle a reçu (message système, questions, fiches, résultats de SeldonH) ;
    //  - sourcedCalcBlocks : demandes de calcul de l'assistant dont les mesures viennent de l'utilisateur ; les autres
    //    sont écartées, avec leurs raisons dans `blocked` (et les bornes choisies par le modèle dans `warnings`).
    QString calcSourceText() const;
    QString receivedText() const;
    // `reused` (facultatif) : mesures absentes de vos messages mais reprises à l'identique d'un résultat de SeldonH (mesure
    // attendue d'une calibration inverse, valeur d'une calculatrice…) : le calcul est lancé, avec une note.
    QVector<QJsonObject> sourcedCalcBlocks(const QVector<QJsonObject>& blocks, QStringList* blocked, QStringList* warnings,
                                           QStringList* reused = nullptr) const;
    // Résultats de SeldonH déjà transmis au modèle (blocs « [Résultat … de SeldonH] », retours d'outils).
    QString seldonResultsText() const;
    void saveChrFromTurn(int turn);
    // Dessine un .chr dans le panneau : scène des Events et, s'il a des phases, scène des phases. `inChat` : avis et
    // vignettes cliquables ajoutés à la discussion (et à l'historique).
    void showChrScenes(const QJsonObject& chr, const QString& name, bool inChat);
    // Ouvre (ou met à jour) l'onglet d'une scène ; `kind` : « events » ou « phases ».
    void showChrScene(const QJsonObject& chr, const QString& kind, const QString& title);
    // Vignette cliquable d'une scène dans la discussion (`fig` : {"chr_scene", "chr", "title"}).
    void addSceneFigure(const QJsonObject& fig);
    void applyPlotBlocks(const QString& answer);
    void activateRemote();                     // configure et active le modèle distant (Préférences)
    // Déclare ou non les outils au modèle distant (mode des Préférences + test mémorisé) ; `probeIfNeeded` : lance le test
    // automatique si le mode est « auto » et qu'aucun test récent n'existe pour ce serveur et ce modèle.
    void applyRemoteTools(bool probeIfNeeded);
    bool remoteActive() const { return settings_.useRemote; }
    void startGeneration();                    // lance la génération pour les tours en cours
    seldon::DateFormat displayFormat() const;  // Préférences, ou format demandé dans la dernière vraie question
    bool runRequestedCalculations();           // blocs ```calcul de la dernière réponse -> calcul + tour de suite

    // Tout ce qui s'affiche passe par ces fonctions : elles gardent aussi le journal d'affichage (display_) qui sert à
    // redessiner la conversation quand on la rouvre depuis l'historique.
    void logUser(const QString& shown);
    void logNotice(const QString& html);
    bool logPlot(const QJsonObject& plot, QString* err = nullptr);   // false (et err) si le tracé est inexploitable
    // Courbes d'une datation calculée : toutes les datations d'une même question vont dans UNE figure (superposées),
    // même si elles arrivent en plusieurs fois (calcul automatique, puis bloc « calcul » ou outils de l'assistant).
    void logDatingPlot(const QJsonObject& plot, int questionTurn);
    int  currentQuestionTurn() const;            // dernier tour posé par l'utilisateur (non synthétique)
    int  newAssistantBubble();                 // bulle du prochain tour (index = turns_.size())
    void logAssistantText(int turn, const QString& markdown, const QString& thinking);
    void setTurnActions(int turn);             // liens « Enregistrer le modèle » / « Copier » sous la réponse
    void resetConversation(bool clearFigures);  // vide l'écran et l'état, sans rien enregistrer ni effacer
    void refreshHistory();                     // relit tout le dossier (au démarrage, après suppression)
    void touchHistoryEntry(const seldon::Conversation& c);   // met à jour la liste sans relire les fichiers

    seldon::AppSettings  settings_;
    seldon::SkillManager skills_;
    seldon::Lexicon      lexicon_;                        // repérage des mots-clés en en, es, it, de

    QThread*             thread_ = nullptr;
    seldon::LlmEngine*   engine_ = nullptr;
    seldon::RemoteEngine* remote_ = nullptr;     // modèle distant (API compatible OpenAI), dans le thread de l'interface
    seldon::ToolsProbe*  toolsProbe_ = nullptr;   // test automatique de l'appel d'outils du serveur distant
    bool                 toolsApplyPending_ = false;   // résultat du test arrivé pendant une réponse : appliqué à la fin

    seldon::ChatView*    chat_ = nullptr;
    seldon::FigurePanel* figures_ = nullptr;
    seldon::HistoryPanel* history_ = nullptr;
    seldon::CollapseStrip* historyStrip_ = nullptr;   // bande toujours visible (à droite du volet ouvert) : replie/déplie l'historique
    QAction*             historyAction_ = nullptr;
    QSplitter*           outer_ = nullptr;            // [historique | bande | (dialogue | graphiques)]
    QPointer<seldon::HelpView> help_;       // onglet d'aide (supprimé si l'utilisateur ferme l'onglet)
    QAction*             figAction_ = nullptr;
    seldon::InputEdit*   input_ = nullptr;
    QPushButton*         sendBtn_ = nullptr;
    QPushButton*         stopBtn_ = nullptr;
    QToolButton*         thinkBtn_ = nullptr;          // « 💭 Réfléchir » : mode réflexion (grisé si le modèle ne le gère pas)
    QToolButton*         attachBtn_ = nullptr;
    QLabel*              attachLabel_ = nullptr;
    QToolButton*         attachClear_ = nullptr;
    QLabel*              modelLabel_ = nullptr;
    QLabel*              statsLabel_ = nullptr;
    QLabel*              quotaLabel_ = nullptr;     // à droite : place restante dans le contexte, quota du fournisseur
    int                  localCtx_ = 0;             // contexte du modèle local chargé (tokens)
    int                  remoteCtx_ = 0;            // contexte du modèle distant (liste /models), 0 = inconnu
    QNetworkAccessManager* limitsNam_ = nullptr;    // GET /models pour connaître ce contexte
    void updateQuota(const seldon::GenStats& st);
    void resetQuota();
    void fetchRemoteContext();
    QProgressBar*        loadBar_ = nullptr;
    QSplitter*           splitter_ = nullptr;
    QSplitter*           inputSplitter_ = nullptr;      // [conversation | saisie], saisie redimensionnable
    QToolButton*         newConvBtn_ = nullptr;         // barre de titre : nouvelle conversation
    QLabel*              convTitle_ = nullptr;          // barre de titre : titre de la conversation en cours
    QToolButton*         renameBtn_ = nullptr;          // barre de titre : renommer la conversation (aussi : double-clic sur le titre)
    QString              convCustomTitle_;              // titre choisi par l'utilisateur ; vide = première question
    void updateConvTitle();
    QString askConversationTitle(const QString& current, bool custom);   // boîte de saisie ; renvoie « \x01 » si annulé
protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
private:
    seldon::ConversationStore store_{ seldon::ConversationStore::defaultDir() };
    QVector<seldon::ConversationInfo> historyItems_;
    QString              convId_;              // vide tant que rien n'a été demandé
    QDateTime            convCreated_;
    QVector<seldon::DisplayItem> display_;     // journal d'affichage de la conversation
    int                  datingPlotTurn_ = -1;     // question dont la figure de datations est datingPlotPage_
    int                  datingPlotItem_ = -1;     // son entrée dans display_
    QPointer<QWidget>    datingPlotPage_;
    int                  datingPlotFig_ = -1;      // son rappel dans le dialogue (indice de chatFigures_)
    // Figures rappelées dans le dialogue (vignettes) : JSON de la courbe et onglet du panneau de droite (nul si fermé).
    struct ChatFigure { QJsonObject plot; QPointer<QWidget> page; };
    QVector<ChatFigure>  chatFigures_;

    QVector<Turn>        turns_;
    QString              raw_;                 // sortie brute du modèle pour le tour en cours
    bool                 startsInThink_ = false;
    bool                 modelReady_ = false;
    bool                 loading_ = false;
    bool                 generating_ = false;
    // Pièces jointes de la prochaine question : plusieurs fichiers possibles (sélection multiple ou 📎 répété ; un fichier
    // de même nom remplace l'ancien). attachName_ : leurs noms, séparés par des virgules (affichage, historique).
    struct Attachment { QString name, text; bool data = false; };   // data : lu par SeldonH (tableau, traces, courbe)
    QVector<Attachment>  attachments_;
    QString              attachName_;
    QString              attachChrName_, attachResultsName_;   // fichier du .chr et des résultats joints
    bool attachOnlyData() const;                   // aucune pièce jointe, ou seulement des données lues par SeldonH
    void attachOne(const QString& path);
    void updateAttachLabel();
    bool                 attachChronoResults_ = false;   // pièce jointe = résultats de ChronoModel (résumé extrait)
    bool                 attachTraces_ = false;          // pièce jointe = traces MCMC lues par SeldonH (gardées pour les calculs)
    bool                 attachTable_ = false;           // pièce jointe = tableau de datations lu par SeldonH (tableau courant)
    QString              attachTableHtml_;               // fiche « tableau lu » montrée à l'envoi
    seldon::chronoresults::Report attachResults_;         // résultats joints, lus
    seldon::chronoresults::Report lastResults_;           // derniers résultats de la conversation (questions suivantes)
    QString              lastResultsName_;
    seldon::Calculator   calc_;                           // calculatrice locale (variables de la conversation)
    QString calcHtml(const QVector<seldon::Calculator::Line>& lines) const;
    QJsonObject          attachChr_;                      // pièce jointe = projet .chr (dessinable)
    QJsonObject          lastChr_;                        // dernier .chr de la conversation (joint ou créé)
    QVector<QJsonObject> chrDates_;                       // dates des .chr joints dans la conversation : noms repris dans les calculs
    QString              lastChrTitle_;
    QPointer<seldon::ChrSceneWidget> eventScene_, phaseScene_;   // onglets des scènes (nuls si fermés)
    QString              modelDesc_;
    seldon::ModelInfo    modelInfo_;            // modèle local chargé (pour « Optimiser pour ce modèle »)
    double               lastLocalTps_ = 0;     // vitesse de génération mesurée sur la dernière réponse locale
    bool                 continuing_ = false;   // génération en cours = suite d'une réponse coupée
    bool                 calcCut_ = false;      // génération arrêtée par SeldonH juste après un bloc de calcul (pas par l'utilisateur)
    // Boucle d'agent du modèle local (12/11/2026) : étapes « bloc calcul → résultat » faites pour la question en cours et
    // plafond déduit de la question (MethodRunner::maxCalcRounds). Hors d'une question (conversation rouverte) : 1 / 1.
    int                  calcRounds_ = 1;
    int                  maxCalcRounds_ = 1;
    QStringList          calcDone_;
    bool                 stepsShown_ = false;
    // Arbre de décision (12/11/2026) : questions fermées posées au modèle avant la réponse (branche « construire un modèle »).
    // Rapport de synthèse (13/11/2026) : déroulé assemblé par SeldonH, synthèse rédigée par le modèle de langage pendant une
    // génération à part (ni affichée, ni ajoutée à la conversation), puis fichier écrit.
    bool                 reporting_ = false;
    QString              reportRaw_, reportPath_, reportPrompt_;
    seldon::report::Report report_;
    void finishReport(const QString& note);              // note vide : synthèse reçue ; sinon raison de son absence
    bool writeReport(QString* error);
    bool                 classifying_ = false;   // génération en cours = réponse à une question de l'arbre
    bool                 measuring_ = false;     // génération en cours = recours pour les mesures de la courbe
    bool                 measureAllowed_ = false; // finishAssistantMessage peut différer le modèle pour ce recours
    QString              measureRaw_;
    struct MeasurePending {
        bool active = false;
        int turn = -1;
        QString curve;
        QStringList missing, notes;
        QVector<seldon::suggest::ToDate> toDate;
    } measurePending_;
    bool                 treeDone_ = false;      // aiguillage terminé : sendMessage reprend avec ses réponses
    bool                 treePending_ = false;   // aiguillage en attente d'une réponse de l'utilisateur (treeAskChoice)
    bool                 treeUserShown_ = false; // question de l'utilisateur déjà affichée (avant la question de SeldonH)
    // Recherche de lieux (OpenStreetMap) : directe (fiche seule) ou avant la question au modèle (archéomagnétisme).
    seldon::geo::Geocoder* geo_ = nullptr;
    enum class GeoMode { None, Direct, Site } geoMode_ = GeoMode::None;
    QStringList          geoQueries_;            // lieux cherchés
    bool                 geoDone_ = false;       // lieux cherchés pour geoQuestion_ : sendMessage reprend
    QString              geoInput_, geoQuestion_;   // zone de saisie et question (q) en attente
    QString              geoContext_;            // coordonnées (ou leur absence) pour le modèle de langage
    QString              geoNoticeHtml_;         // fiche des coordonnées, affichée sous la question
    seldon::geo::StaticMap* map_ = nullptr;       // carte statique d'une demande directe (panneau des graphiques)
    QString              mapConv_, mapTitle_;    // conversation et titre de la carte en cours de chargement
    QString              treeInput_, treeQuestion_, treeQk_, treeNode_, classRaw_;
    QStringList          treeEarlier_;           // questions précédentes de la conversation
    QStringList          treeShown_;             // chemin pour l'utilisateur (« courbe : non › stratigraphie : oui »)
    QJsonArray           treeTrace_;             // chemin détaillé, gardé dans l'export du prompt
    QJsonArray           treeTraceForPrompt_;
    QJsonObject          shadowRoute_;           // aiguillage en ombre du tour (chemin par les détecteurs seuls ; export du prompt)
    QVector<QPair<QString, QString>> treePath_;  // (nœud, choix) de la racine à la feuille
    QStringList          treeSkills_;            // fiches du chemin (« ajoute » et feuille)
    QJsonObject          treeParams_;            // paramètres de la feuille (« courbe », « strati »)   // marche à suivre d'un modèle déjà montrée dans la conversation (ensuite : rappel court)             // demandes déjà exécutées pour la question en cours (JSON compact) : pas de doublon
};

#endif // MAINWINDOW_H
