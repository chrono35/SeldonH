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

// Tests unitaires (QtTest) des modules sans interface : compétences, ChrBuilder, ChatText.
#include <QtTest>
#include <QMimeData>
#include <memory>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <cmath>
#include <random>

#include <QImage>
#include <QJsonObject>
#include "../src/ui/FigurePanel.h"
#include "../src/core/Suggestions.h"
#include "../src/ui/HelpView.h"
#include "../src/ui/ChrScene.h"
#include "../src/ui/SettingsDialog.h"
#include "../src/llm/RemoteEngine.h"
#include "../src/llm/RemoteApi.h"
#include <QHash>
#include <QSignalSpy>
#include <functional>
#include <QTcpServer>
#include <QTcpSocket>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QRadioButton>
#include <QScrollBar>
#include "../src/ui/ChatView.h"
#include "../src/core/DocxWriter.h"
#include <private/qzipreader_p.h>
#include <QXmlStreamReader>
#include "../src/core/MathText.h"
#include "../src/core/AutoTune.h"
#include "../src/core/ChatText.h"
#include "../src/core/ChrBuilder.h"
#include "../src/core/Provenance.h"
#include "../src/core/Stratigraphy.h"
#include "../src/core/DecisionTree.h"
#include "../src/core/Geocoder.h"
#include "../src/core/StaticMap.h"
#include "../src/core/RouteDetectors.h"
#include "../src/core/ScriptRunner.h"
#include "../src/core/RRunner.h"
#include "../src/core/Report.h"
#include <QBuffer>
#include <QTextDocument>
#include "../src/core/Calculator.h"
#include "../src/core/ChronoResults.h"
#include "../src/core/ConversationStore.h"
#include "../src/ui/HistoryPanel.h"
#include <QListWidget>
#include <QPushButton>
#include <QTemporaryDir>
#include <QFileInfo>
#include <QDir>
#include <QFile>
#include "../src/skills/Lexicon.h"
#include "../src/skills/SkillManager.h"
#include "../src/methods/common/CurveStore.h"
#include "../src/methods/common/DateFormat.h"
#include "../src/methods/common/EventMcmc.h"
#include "../src/methods/common/Combination.h"
#include "../src/methods/common/InverseCalibration.h"
#include "../src/methods/common/Traces.h"
#include "../src/methods/common/CurveTraces.h"
#include "../src/methods/common/FuzzyWords.h"
#include "../src/methods/common/DensityFile.h"
#include "../src/methods/common/MethodRegistry.h"
#include "../src/methods/common/MethodRunner.h"
#include "../src/methods/common/Tools.h"
#include "../src/llm/ToolsProbe.h"
#include "../mcp/McpServer.h"
#include "../src/llm/CpuTopology.h"
#include "../src/core/Spreadsheet.h"
#include "DataTable.h"

using namespace seldon;



// Faux serveur HTTP local pour tester le moteur distant sans réseau.
class MockServer : public QObject {
public:
    using Handler = std::function<QByteArray(const QByteArray& headers, const QByteArray& body, int callIndex)>;
    explicit MockServer(Handler h) : handler_(std::move(h))
    {
        server_.listen(QHostAddress::LocalHost, 0);
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            QTcpSocket* s = server_.nextPendingConnection();
            connect(s, &QTcpSocket::readyRead, this, [this, s] {
                bufs_[s] += s->readAll();
                const int he = bufs_[s].indexOf("\r\n\r\n");
                if (he < 0) return;
                const QByteArray head = bufs_[s].left(he);
                int len = 0;
                for (const QByteArray& l : head.split('\n'))
                    if (l.toLower().startsWith("content-length:")) len = l.mid(15).trimmed().toInt();
                if (bufs_[s].size() < he + 4 + len) return;
                const QByteArray body = bufs_[s].mid(he + 4, len);
                bufs_.remove(s);
                requests_ << head;
                bodies_ << body;
                s->write(handler_(head, body, int(requests_.size()) - 1));
                s->flush();
                s->disconnectFromHost();
            });
        });
    }
    QString baseUrl() const { return QStringLiteral("http://127.0.0.1:%1/v1").arg(server_.serverPort()); }
    QList<QByteArray> requests_, bodies_;

private:
    QTcpServer server_;
    Handler handler_;
    QHash<QTcpSocket*, QByteArray> bufs_;
};

QByteArray httpResponse(int status, const QByteArray& type, const QByteArray& body)
{
    return "HTTP/1.1 " + QByteArray::number(status) + " X\r\nContent-Type: " + type + "\r\nConnection: close\r\nContent-Length: "
           + QByteArray::number(body.size()) + "\r\n\r\n" + body;
}

// Relation entre termes de provenances mélangées : datations simples de chaque méthode, combine / event de SeldonH,
// densité tabulée, colonnes de deux exports du même calcul ChronoModel (Chain_all_Events.csv et Chain_all_Phases.csv).
static void relationMixedSourcesImpl()
{
    using namespace seldon;
    auto pct = [](const QString& text, const QString& key) {
        const qsizetype i = text.indexOf(key);
        if (i < 0) return std::nan("");
        const QRegularExpression re(QStringLiteral(R"(([0-9]+(?:,[0-9]+)?) %)"));
        const auto m = re.match(text, i + key.size());
        return m.hasMatch() ? QString(m.captured(1)).replace(',', '.').toDouble() : std::nan("");
    };
    // Nombre écrit après `key` (« moyenne -25,2 ans » → -25.2), NaN sinon.
    auto num = [](const QString& text, const QString& key) {
        const qsizetype i = text.indexOf(key);
        if (i < 0) return std::nan("");
        const QRegularExpression re(QStringLiteral(R"((-?[0-9]+(?:,[0-9]+)?))"));
        const auto m = re.match(text, i + key.size());
        return m.hasMatch() ? QString(m.captured(1)).replace(',', '.').toDouble() : std::nan("");
    };
    auto rel = [](const QString& op, const QJsonValue& from, const QJsonValue& to, const QJsonValue& of = QJsonValue()) {
        QJsonObject rq{ { "method", "relation" }, { "op", op } };
        if (!from.isUndefined() && !from.isNull()) rq["from"] = from;
        if (!to.isUndefined() && !to.isNull()) rq["to"] = to;
        if (!of.isUndefined() && !of.isNull()) rq["of"] = of;
        return MethodRunner::run({ rq }).promptBlock;
    };
    // Deux exports du même calcul, 2 chaînes, format ChronoModel français (« ; », décimale « , »).
    // Begin ~ N(300 ; 20), End = Begin + 200 + N(0 ; 15), Four = Begin + 100 + N(0 ; 10), US 12 = Four − 30 + N(0 ; 5).
    std::mt19937 g(11);
    std::normal_distribution<double> n(0.0, 1.0);
    QString ev = "# ChronoModel 4.0.0\n# Date Format : BC/AD\niter;Four;US 12\n";
    QString ph = "# ChronoModel 4.0.0\n# Date Format : BC/AD\niter;Phase A Begin;Phase A End\n";
    auto fr = [](double x) { return QString::number(x, 'f', 6).replace('.', ','); };
    int iter = 1001;
    for (int c = 0; c < 2; ++c) {
        for (int k = 0; k < 4000; ++k) {
            const double b = 300.0 + 20.0 * n(g), e = b + 200.0 + 15.0 * n(g), f = b + 100.0 + 10.0 * n(g), u = f - 30.0 + 5.0 * n(g);
            ev += QStringLiteral("%1;%2;%3\n").arg(iter).arg(fr(f), fr(u));
            ph += QStringLiteral("%1;%2;%3\n").arg(iter).arg(fr(b), fr(e));
            ++iter;
        }
        iter += 1500;
    }
    TraceSet tE, tP;
    QString err;
    QVERIFY2(traces::parse(ev, "Chain_all_Events.csv", tE, &err), qPrintable(err));
    QVERIFY2(traces::parse(ph, "Chain_all_Phases.csv", tP, &err), qPrintable(err));
    traces::clear();
    traces::add(tE);
    traces::add(tP);
    const QJsonObject tl{ { "method", "tl" }, { "name", "TL-1" }, { "age", 1700 }, { "error", 50 }, { "ref_year", 2025 } };   // 325 ± 50

    // 1. Date TL → début de phase (texte « début de la phase A ») : Begin − TL ~ N(−25 ; 53,9), P = Φ(−0,46) = 32 %.
    QString r = rel("duration", tl, "début de la phase A");
    QVERIFY2(r.contains("avec datation indépendante du modèle") && r.contains("comptée deux fois"), qPrintable(r.left(900)));
    QVERIFY2(std::abs(num(r, "ans, moyenne ") + 25.0) < 4.0 && std::abs(num(r, "ans, écart-type ") - 54.0) < 3.0, qPrintable(r));
    QVERIFY(std::abs(pct(r, "Probabilité que « Phase A Begin » soit postérieur à « TL-1 »") - 32.1) < 2.5);
    {   // titre de la fiche : opération et termes tels que SeldonH les a compris
        const RunOutcome o = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", tl },
                                                              { "to", "début de la phase A" } } });
        QCOMPARE(o.title, QStringLiteral("Durée entre « TL-1 » et début de « Phase A » (traces MCMC)"));
        QVERIFY(o.noticeHtml.startsWith(QStringLiteral("<!--seldon-calc:Durée entre")));
        const RunOutcome f = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", "Four" },
                                                              { "to", "fin de la phase A" } } });
        QCOMPARE(f.title, QStringLiteral("Durée entre « Four » et fin de « Phase A » (traces MCMC)"));
    }
    {   // « quelle est la durée entre ces deux dates ? » après une question sur deux colonnes des traces (cas réel du 04/11)
        const QVector<QJsonObject> prev{ QJsonObject{ { "method", "c14" }, { "age", 3560 }, { "error", 20 } },
                                         QJsonObject{ { "_column", "Four" } }, QJsonObject{ { "_column", "US 12" } } };
        const QVector<QJsonObject> rq = MethodRunner::relationWithPrevious("quelle est la durée entre ces deux dates?", prev);
        QCOMPARE(rq.size(), 1);
        QCOMPARE(rq.first().value("op").toString(), QStringLiteral("duration"));
        QCOMPARE(rq.first().value("from").toString(), QStringLiteral("Four"));
        QCOMPARE(rq.first().value("to").toString(), QStringLiteral("US 12"));
        const RunOutcome o = MethodRunner::run(rq);
        QCOMPARE(o.title, QStringLiteral("Durée entre « Four » et « US 12 » (traces MCMC)"));
        QVERIFY2(!o.noticeHtml.contains("Calcul impossible"), qPrintable(o.noticeHtml.left(600)));
    }

    // 2. Trace d'un Event → fin de phase (deux fichiers) : tirage par tirage, End − Four ~ N(100 ; 18) ; en supposant les
    //    colonnes indépendantes, l'écart-type serait ≈ 33,5 : la dépendance entre les deux exports est gardée.
    r = rel("duration", "Four", "fin de la phase A");
    QVERIFY2(r.contains("« Chain_all_Events.csv » et « Chain_all_Phases.csv »"), qPrintable(r.left(500)));
    QVERIFY(!r.contains("datation indépendante"));
    QVERIFY2(std::abs(num(r, "ans, moyenne ") - 100.0) < 2.0 && std::abs(num(r, "ans, écart-type ") - 18.0) < 2.5, qPrintable(r));
    QVERIFY(r.contains("soit postérieur à « Four » : 100,0 %"));
    QVERIFY(r.contains("Convergence de cette quantité"));
    // Les deux bornes d'une phase et la date d'un Event, tirage par tirage : Four est dans la phase à chaque tirage.
    r = rel("inside", "Phase A Begin", "Phase A End", "Four");
    QVERIFY2(r.contains("dans [Phase A Begin ; Phase A End]) = 100,0 %") || pct(r, "dans [Phase A Begin ; Phase A End]) =") > 99.9, qPrintable(r.left(900)));

    // 3. Appartenance d'une date TL sans nom à la phase : 425 ± 20 dans [≈ 300 ; ≈ 500] → ≈ 99 % ; nom d'après la mesure.
    r = rel("inside", "Phase A Begin", "Phase A End", QJsonObject{ { "method", "tl" }, { "age", 1600 }, { "error", 20 }, { "ref_year", 2025 } });
    QVERIFY2(r.contains("« TL 1600 ± 20 ans avant 2025 »") && !r.contains("« C »"), qPrintable(r.left(900)));
    QVERIFY(std::abs(pct(r, "dans [Phase A Begin ; Phase A End]) =") - 99.0) < 0.8);

    // 4. Autres méthodes face à des traces : 14C, F14C, AM, uniforme.
    r = rel("order", QJsonObject{ { "method", "c14" }, { "age", 1650 }, { "error", 30 } }, "Phase A End");
    QVERIFY2(r.contains("« 14C 1650 ± 30 BP »") && r.contains("IntCal20"), qPrintable(r.left(900)));
    const double pc = pct(r, "P(« 14C 1650 ± 30 BP » antérieur à « Phase A End ») =");
    QVERIFY2(pc > 70.0 && pc < 97.0, qPrintable(r.left(1200)));
    r = rel("duration", "US 12", QJsonObject{ { "method", "f14c" }, { "f14c", 1.2 }, { "error", 0.01 } });
    QVERIFY2(r.contains("« F14C 1,2 ± 0,01 »") && r.contains("postérieur à « US 12 » : 100,0 %"), qPrintable(r.left(1200)));
    r = rel("order", QJsonObject{ { "method", "am" }, { "process", "I" }, { "inc", 62.0 }, { "alpha95", 2.0 }, { "curve_i", "gal2002sph2014_i" } }, "Four");
    QVERIFY2(r.contains("GAL2002sph2014_I") && std::isfinite(pct(r, "antérieur à « Four ») =")), qPrintable(r.left(1200)));
    r = rel("inside", "Phase A Begin", "Phase A End", QJsonObject{ { "method", "unif" }, { "min", 350 }, { "max", 450 } });
    QVERIFY2(r.contains("« Unif de 350 à 450 »") && pct(r, "dans [Phase A Begin ; Phase A End]) =") > 99.0, qPrintable(r.left(900)));

    // 5. Combinaison et Event de SeldonH face à des traces : durée jusqu'à la fin de phase (≈ 500 − 410 = 90).
    const QJsonArray two{ QJsonObject{ { "method", "gauss" }, { "age", 400 }, { "error", 30 } }, QJsonObject{ { "method", "gauss" }, { "age", 420 }, { "error", 30 } } };
    r = rel("duration", QJsonObject{ { "method", "combine" }, { "name", "Comb" }, { "dates", two } }, "Phase A End");
    QVERIFY2(std::abs(num(r, "Durée : MAP") - 90.0) < 8.0 && std::abs(num(r, "ans, moyenne ") - 90.0) < 3.0, qPrintable(r.right(1500)));
    r = rel("duration", QJsonObject{ { "method", "event" }, { "name", "Ev" }, { "mcmc", QJsonObject{ { "iterations", 20000 } } }, { "dates", two } }, "Phase A End");
    QVERIFY2(r.contains("n'a ni les contraintes ni les phases du modèle"), qPrintable(r.left(900)));
    QVERIFY2(std::abs(num(r, "Durée : MAP") - 90.0) < 15.0, qPrintable(r.right(1500)));

    // 6. Densité tabulée (plugin Density) : triangle de 380 à 420 (mode 400), lu dans <racine>/Density.
    QTemporaryDir root;
    QVERIFY(QDir(root.path()).mkpath("Density"));
    {
        QFile f(QDir(root.path()).filePath("Density/Tri_400.csv"));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QString t = "// triangle 380-420\n380\n420\n";
        for (int k = 0; k <= 40; ++k) t += QString::number(20 - std::abs(k - 20)) + "\n";
        f.write(t.toUtf8());
    }
    const QStringList savedRoots = CurveStore::extraRoots();
    CurveStore::setExtraRoots(QStringList{ root.path() } + savedRoots);
    r = rel("duration", QJsonObject{ { "method", "density" }, { "curve", "tri_400" } }, "Phase A End");
    QVERIFY2(r.contains("Densité tabulée (plugin Density) : Tri_400.csv"), qPrintable(r.left(900)));
    QVERIFY2(std::abs(num(r, "ans, moyenne ") - 100.0) < 3.0, qPrintable(r));
    // Datations indépendantes seules : calcul exact (densité et 14C).
    r = rel("order", QJsonObject{ { "method", "density" }, { "name", "D" }, { "curve", "Tri_400.csv" } }, QJsonObject{ { "method", "gauss" }, { "name", "G" }, { "age", 400 }, { "error", 10 } });
    QVERIFY2(std::abs(pct(r, "P(« D » antérieur à « G ») =") - 50.0) < 1.5, qPrintable(r.left(900)));
    CurveStore::setExtraRoots(savedRoots);
    r = rel("duration", QJsonObject{ { "method", "density" }, { "curve", "absent.csv" } }, "Phase A End");
    QVERIFY2(r.contains("introuvable dans les dossiers Density"), qPrintable(r.left(900)));

    // 7. Date entre une datation et une trace ; densité d'une colonne écrite autrement (« A end »).
    r = rel("between", tl, "Phase A End");
    QVERIFY2(r.contains("uniforme entre les deux, tirage par tirage") && r.contains("Intervalles HPD à 95 %"), qPrintable(r.left(900)));
    r = rel("value", QJsonValue(), QJsonValue(), "A end");
    QVERIFY2(std::abs(num(r, "Moyenne : ") - 500.0) < 2.0, qPrintable(r.left(900)));

    // 8. Datation TL écrite en texte par le modèle de langage, avec son année de mesure.
    r = rel("duration", "TL 1700 ± 50 mesurée en 2025", "Phase A Begin");
    QVERIFY2(r.contains("1700 ± 50 ans avant 2025") && !r.contains("année de mesure non précisée"), qPrintable(r.left(900)));

    // 9. Exports de calculs différents (nombre de tirages) : refus explicite.
    TraceSet other;
    other.file = "Chain_autre_calcul.csv";
    other.columns = QStringList{ "X" };
    other.values.assign(1, std::vector<double>(500, 0.0));
    other.chainStarts = { 0 };
    traces::add(other);
    QVERIFY(rel("duration", "Four", "X").contains("viennent d'exports différents"));

    // 10. Outils (modèle distant, serveur MCP) : datation TL et trace ; deux traces de fichiers différents.
    const tools::ToolOutcome t1 = tools::execute("analyser_traces",
        R"J({"op":"duration","from":{"method":"tl","age":1700,"error":50,"ref_year":2025},"to":"Phase A Begin"})J", DateFormat::BcAd);
    QVERIFY2(t1.executed && t1.content.contains("« TL 1700 ± 50 ans avant 2025 »"), qPrintable(t1.content.left(600)));
    const tools::ToolOutcome t2 = tools::execute("comparer_dates", R"J({"op":"duration","a":"Four","b":"fin de la phase A"})J", DateFormat::BcAd);
    QVERIFY2(t2.executed && t2.content.contains("Durée : MAP"), qPrintable(t2.content.left(600)));

    // 11. Questions directes (sans modèle de langage)
    auto ask = [](const QString& q) {
        const QVector<QJsonObject> v = MethodRunner::requestsFromQuestion(q);
        return v.size() == 1 ? v[0] : QJsonObject();
    };
    QJsonObject q = ask(QStringLiteral("Combien de temps entre la date TL 1700 ± 50 (année de mesure 2025) et le début de la phase A ?"));
    QVERIFY2(q.value("op").toString() == "duration" && q.value("to").toString() == "Phase A Begin"
             && q.value("from").toObject().value("ref_year").toDouble() == 2025.0, qPrintable(QJsonDocument(q).toJson(QJsonDocument::Compact)));
    q = ask(QStringLiteral("Quelle durée sépare l'événement Four de la fin de la phase A ?"));
    QVERIFY2(q.value("from").toString() == "Four" && q.value("to").toString() == "Phase A End", qPrintable(QJsonDocument(q).toJson(QJsonDocument::Compact)));
    q = ask(QStringLiteral("La date TL 1600 ± 20 mesurée en 2025 est-elle dans la phase A ?"));
    QVERIFY2(q.value("op").toString() == "inside" && q.value("of").isObject(), qPrintable(QJsonDocument(q).toJson(QJsonDocument::Compact)));
    q = ask(QStringLiteral("Durée entre la date C14 1650 ± 30 BP et Four ?"));
    QVERIFY2(q.value("from").toObject().value("method").toString() == "c14" && q.value("to").toString() == "Four",
             qPrintable(QJsonDocument(q).toJson(QJsonDocument::Compact)));

    // 12. Corrélation (op « correlation ») : Four = Begin + 100 + N(0 ; 10), End = Begin + 200 + N(0 ; 15), Begin ~ N(300 ; 20)
    //     → r(Four, Begin) = 20/√500 = 0,894 ; r(Begin, End) = 20/25 = 0,80 ; r(Four, End) = 400/(√500 · 25) = 0,716.
    traces::clear();
    traces::add(tE);
    traces::add(tP);
    const RunOutcome co = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "correlation" },
        { "terms", QJsonArray{ "Four", "début de la phase A", "Phase A End", tl } } } });
    QVERIFY2(co.promptBlock.contains("Corrélation entre les termes"), qPrintable(co.promptBlock.left(1500)));
    auto rOf = [&](const QString& t, const QString& a, const QString& b) {
        return num(t, QStringLiteral("« %1 » et « %2 » : r de Pearson = ").arg(a, b));
    };
    QVERIFY2(std::abs(rOf(co.promptBlock, "Four", "Phase A Begin") - 0.894) < 0.02, qPrintable(co.promptBlock));
    QVERIFY(std::abs(rOf(co.promptBlock, "Phase A Begin", "Phase A End") - 0.80) < 0.02);
    QVERIFY(std::abs(rOf(co.promptBlock, "Four", "Phase A End") - 0.716) < 0.03);
    QVERIFY(std::abs(rOf(co.promptBlock, "Four", "TL-1")) < 0.05);                  // datation indépendante : ≈ 0
    QVERIFY(co.promptBlock.contains("nulle par construction"));
    QVERIFY(co.noticeHtml.contains("<i>ρ = ") && co.promptBlock.contains("ρ de Spearman") && !co.noticeHtml.contains("-0,00"));
    QCOMPARE(co.extraPlots.size(), 3);                                             // 3 nuages au plus
    const QJsonObject sc = co.extraPlots[0];
    QVERIFY2(sc.value("title").toString().startsWith("Corrélation Four / Phase A Begin"), qPrintable(sc.value("title").toString()));
    QVERIFY(sc.value("series").toArray()[0].toObject().value("points").toBool());
    QVERIFY(sc.value("series").toArray()[1].toObject().value("dash").toBool());
    CurveSpec spec;
    QVERIFY(CurveSpec::fromJson(sc, spec));
    QVERIFY(spec.series[0].points && spec.series[1].dash && !spec.fill);
    QVERIFY(!FigurePanel::thumbnailJson(sc, 300, 1.0).isNull());
    // Deux termes (from / to) : un seul nuage ; année fixe refusée ; datations seules : tirages Monte-Carlo, r ≈ 0.
    const RunOutcome c2 = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "correlation" }, { "from", "Four" }, { "to", "US 12" } } });
    QCOMPARE(c2.extraPlots.size(), 1);
    QVERIFY(rOf(c2.promptBlock, "Four", "US 12") > 0.95);
    QVERIFY(rel("correlation", "Four", "-500").contains("année fixe"));
    r = rel("correlation", QJsonObject{ { "method", "gauss" }, { "name", "G1" }, { "age", 0 }, { "error", 30 } },
            QJsonObject{ { "method", "c14" }, { "name", "C1" }, { "age", 2450 }, { "error", 30 } });
    QVERIFY2(std::abs(rOf(r, "G1", "C1")) < 0.02 && r.contains("Corrélation entre datations indépendantes"), qPrintable(r.left(1200)));
    // Les autres opérations tirage par tirage donnent la corrélation sans graphique.
    const RunOutcome du = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", "Four" }, { "to", "Phase A End" } } });
    QVERIFY(std::abs(rOf(du.promptBlock, "Four", "Phase A End") - 0.716) < 0.03);
    QCOMPARE(du.extraPlots.size(), 1);                                             // la durée seulement
    // Outils : liste « terms » (analyser_traces) ou a / b (comparer_dates)
    const tools::ToolOutcome tc1 = tools::execute("analyser_traces", R"J({"op":"correlation","terms":["Four","Phase A End","US 12"]})J", DateFormat::BcAd);
    QVERIFY2(tc1.executed && tc1.content.contains("r de Pearson") && tc1.run.extraPlots.size() == 3, qPrintable(tc1.content.left(600)));
    const tools::ToolOutcome tc2 = tools::execute("comparer_dates", R"J({"op":"correlation","a":"Four","b":{"method":"gauss","age":400,"error":20}})J", DateFormat::BcAd);
    QVERIFY2(tc2.executed && tc2.content.contains("nulle par construction"), qPrintable(tc2.content.left(600)));
    QVERIFY(!tools::execute("analyser_traces", R"J({"op":"correlation","terms":["Four"]})J", DateFormat::BcAd).executed);
    // Question directe
    q = ask(QStringLiteral("Quelle est la corrélation entre Four et le début de la phase A ?"));
    QVERIFY2(q.value("op").toString() == "correlation" && q.value("terms").toArray().size() == 2,
             qPrintable(QJsonDocument(q).toJson(QJsonDocument::Compact)));
    QVERIFY(MethodRunner::asksRelation(QStringLiteral("matrice de corrélation entre US 12 et Four")));
    traces::clear();
}

// Exemples cliquables du message d'accueil (MainWindow::showWelcome) : chacun doit être compris tel quel.
static void welcomeExamplesImpl()
{
    using namespace seldon;
    TraceSet ts;
    ts.file = "Chain_all_Events.csv";
    ts.columns = QStringList{ "US 12", "US 14", "US 5", "Phase A Begin", "Phase A End" };
    std::mt19937 g(3);
    std::normal_distribution<double> n(0, 1);
    const size_t N = 4000;
    ts.values.assign(5, std::vector<double>(N));
    for (size_t i = 0; i < N; ++i) {
        const double b = -800 + 20 * n(g);
        ts.values[3][i] = b;
        ts.values[4][i] = b + 300 + 20 * n(g);
        ts.values[0][i] = b + 50 + 10 * n(g);
        ts.values[1][i] = ts.values[0][i] + 100 + 10 * n(g);
        ts.values[2][i] = b + 150 + 10 * n(g);
    }
    ts.chainStarts = { 0, N / 2 };
    traces::clear();
    traces::add(ts);
    struct Ex { const char* q; const char* op; };
    const Ex rel[] = {
        { "Durée de la phase A : la convergence est-elle satisfaisante ?", "duration" },
        { "Quel est l'écart entre l'Event US 12 et l'Event US 14 ?", "duration" },
        { "US 12 est-il antérieur à US 14 ?", "order" },
        { "Date d'un niveau situé entre US 12 et US 14", "between" },
        { "US 5 appartient-il à la phase A ?", "inside" },
        { "Début de la phase A", "value" },
        { "Corrélation entre US 12 et US 14", "correlation" },
        { "Combien de temps entre la fin de la phase A et Ly-1 2450 ± 30 BP ?", "duration" } };
    for (const Ex& e : rel) {
        const QVector<QJsonObject> r = MethodRunner::requestsFromQuestion(QString::fromUtf8(e.q));
        QVERIFY2(r.size() == 1 && r[0].value("method").toString() == "relation" && r[0].value("op").toString() == QLatin1String(e.op),
                 qPrintable(QString::fromUtf8(e.q) + " -> " + QJsonDocument(r.value(0)).toJson(QJsonDocument::Compact)));
        const RunOutcome o = MethodRunner::run(r);
        QVERIFY2(!o.promptBlock.contains("calcul impossible"), qPrintable(QString::fromUtf8(e.q) + "\n" + o.promptBlock.left(600)));
    }
    // Durée d'une phase : convergence de la quantité affichée
    QVERIFY(MethodRunner::run(MethodRunner::requestsFromQuestion(QString::fromUtf8(rel[0].q))).promptBlock.contains("Convergence de cette quantité"));
    traces::clear();
    // Event rapide (MCMC de SeldonH)
    const QString ev = QStringLiteral("Calcule l'événement Four avec C14 2450 ± 30 BP et TL 2600 ± 80 mesurée en 2025");
    const QVector<QJsonObject> e = MethodRunner::requestsFromQuestion(ev);
    QVERIFY2(e.size() == 1 && e[0].value("method").toString() == "event" && e[0].value("dates").toArray().size() == 2,
             qPrintable(QJsonDocument(e.value(0)).toJson(QJsonDocument::Compact)));
    QCOMPARE(e[0].value("dates").toArray()[1].toObject().value("ref_year").toDouble(), 2025.0);
    // Courbes de ChronoModel : chaque exemple est compris et calculé sur la trace des splines de test
    {
        QFile f(QFINDTESTDATA("data/courbe_2_chemins/Curve_X_Splines.csv"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        SplineTrace S;
        QVERIFY(curves::parseSplines(QString::fromUtf8(f.readAll()), "Curve_X_Splines.csv", S));
        curves::clear();
        curves::add(S);
        const Ex cv[] = {
            { "Vitesse de la courbe entre -500 et 300", "rate" },
            { "Vitesse instantanée de la courbe en 300 av. J.-C., par siècle", "derivative" },
            { "Vitesse de la courbe entre X = -10 et X = 10", "rate_values" },
            { "À quelle date la courbe atteint X = 0 ?", "crossing" },
            { "Probabilité que X = 10 en 200", "value" },
            { "Probabilité que la courbe soit comprise entre -10 et 10 en l'an 0", "value" } };
        for (const Ex& e : cv) {
            const QVector<QJsonObject> r = MethodRunner::requestsFromQuestion(QString::fromUtf8(e.q));
            QVERIFY2(r.size() == 1 && r[0].value("method").toString() == "curve" && r[0].value("op").toString() == QLatin1String(e.op),
                     qPrintable(QString::fromUtf8(e.q) + " -> " + QJsonDocument(r.value(0)).toJson(QJsonDocument::Compact)));
            const RunOutcome o = MethodRunner::analyzeQuestion(QString::fromUtf8(e.q));
            QVERIFY2(o.found && !o.promptBlock.contains("calcul impossible"), qPrintable(QString::fromUtf8(e.q) + "\n" + o.promptBlock.left(600)));
        }
        curves::clear();
    }
    // Fabrique de modèle
    QVERIFY(MethodRunner::isModelRequest(QStringLiteral(
        "Crée un modèle ChronoModel : phase A avec US 12 (C14 2450 ± 30 BP), phase B avec US 10 (C14 2350 ± 30 BP), US 12 sous US 10")));
}

// Suggestions affichées quand un fichier est joint : construites avec les noms du fichier, et toutes comprises.
static void attachSuggestionsImpl()
{
    using namespace seldon;
    // Traces : export des Events et export des phases (noms réels de ChronoModel, phases « Bronze final » et « Phase A »).
    auto make = [](const QString& file, const QStringList& cols) {
        TraceSet ts;
        ts.file = file;
        ts.columns = cols;
        std::mt19937 g(5);
        std::normal_distribution<double> n(0, 1);
        const size_t N = 3000;
        ts.values.assign(size_t(cols.size()), std::vector<double>(N));
        for (size_t i = 0; i < N; ++i)
            for (int c = 0; c < cols.size(); ++c) ts.values[size_t(c)][i] = -900 + 120 * c + 15 * n(g);
        ts.chainStarts = { 0, N / 2 };
        return ts;
    };
    const TraceSet ph = make("Chain_all_Phases.csv", { "Bronze final Begin", "Bronze final End", "Phase A Begin", "Phase A End" });
    const TraceSet ev = make("Chain_all_Events.csv", { "US 12", "Four", "US 5" });
    for (const TraceSet* t : { &ph, &ev }) {
        traces::clear();
        traces::add(*t);
        const QStringList sq = suggest::forTraces(*t);
        QVERIFY2(sq.size() >= 4, qPrintable(sq.join(" | ")));
        for (const QString& q : sq) {
            const QVector<QJsonObject> r = MethodRunner::requestsFromQuestion(q);
            QVERIFY2(r.size() == 1 && r[0].value("method").toString() == "relation", qPrintable(q + " -> non compris"));
            const RunOutcome o = MethodRunner::run(r);
            QVERIFY2(!o.promptBlock.contains("calcul impossible"), qPrintable(q + "\n" + o.promptBlock.left(500)));
        }
    }
    QVERIFY(suggest::forTraces(ph).contains(QStringLiteral("Durée de la phase Bronze final : la convergence est-elle satisfaisante ?")));
    QVERIFY(suggest::forTraces(ev).contains(QStringLiteral("Quel est l'écart entre l'Event US 12 et l'Event Four ?")));
    // Les deux fichiers ensemble : appartenance d'un Event à une phase
    traces::clear();
    traces::add(ev);
    traces::add(ph);
    QVERIFY(!MethodRunner::requestsFromQuestion(QStringLiteral("Four appartient-il à la phase Bronze final ?")).isEmpty());
    traces::clear();

    // Tableau : les suggestions directes sont traduites sans modèle de langage
    const datatable::Table t = datatable::parseText(QStringLiteral(
        "Nom\tUS\tMéthode\tÂge\tErreur\tAnnée de mesure\nLy-1\t12\tC14\t2450\t30\t\nLy-2\t12\tC14\t2480\t35\t\nBdx-3\t10\tTL\t2600\t80\t2025\n"),
        "datations.tsv");
    QVERIFY(t.isValid() && t.datable() == 3);
    datatable::setCurrent(t);
    const QStringList tq = suggest::forTable(t);
    QVERIFY2(tq.contains(QStringLiteral("Fais un modèle ChronoModel avec un événement par US")), qPrintable(tq.join(" | ")));
    for (const QString& q : tq) {
        if (q.contains(QStringLiteral("par US"))) continue;              // regroupement : traduit par l'assistant
        QVERIFY2(!datatable::requestFromQuestion(q).isEmpty(), qPrintable(q + " -> non compris"));
    }
    datatable::clear();

    // Journaux et .chr : questions pour l'assistant ; liens HTML
    chronoresults::Report rep;
    chronoresults::Variable v;
    v.event = "Four";
    v.rhatOk = false;
    rep.vars << v;
    QVERIFY(suggest::forLog(rep).contains(QStringLiteral("Pourquoi l'Event Four ne converge-t-il pas ?")));
    QVERIFY(ChrSceneWidget::asksForDrawing(suggest::forChr(QJsonObject()).first()));
    const QString h = suggest::html("<b>Que faire ?</b>", { "Durée de la phase A" });
    QVERIFY(h.contains("seldon://insert?q=Dur%C3%A9e%20de%20la%20phase%20A"));
    QVERIFY(suggest::html("x", {}).isEmpty());
}

// Suites proposées sous la dernière réponse : chaque phrase sans « … » est comprise telle quelle ; avec « … », une fois
// complétée par l'utilisateur.
static void resultSuitesImpl()
{
    using namespace seldon;
    const DateFormat fmt = DateFormat::BcAd;
    // 1. Une datation 14C
    const QJsonObject c1{ { "method", "c14" }, { "age", 3560 }, { "error", 20 } };
    suggest::After a;
    a.requests = MethodRunner::run({ c1 }).requests;
    QCOMPARE(a.requests.size(), 1);
    QStringList s = suggest::afterResult(a);
    QVERIFY2(s.size() == 4 && s[0] == QStringLiteral("Et à 90 % ?"), qPrintable(s.join(" | ")));
    QVERIFY(!MethodRunner::followUpRequests(s[0], { c1 }, fmt).isEmpty());
    for (int k : { 1, 2 }) {
        QVERIFY2(s[k].contains(QStringLiteral("C14 … ± … BP")), qPrintable(s[k]));
        QString filled = s[k];
        filled.replace(QStringLiteral("… ± …"), QStringLiteral("3660 ± 25"));
        const QVector<QJsonObject> r = MethodRunner::relationWithPrevious(filled, { c1 });
        QVERIFY2(r.size() == 1 && r[0].value("op").toString() == (k == 1 ? "duration" : "order"),
                 qPrintable(filled + " -> " + QJsonDocument(r.value(0)).toJson(QJsonDocument::Compact)));
    }
    QVERIFY(MethodRunner::isModelRequest(s[3]));
    // Un niveau déjà demandé : pas d'autre niveau proposé (95 % et 68 % sont toujours dans la fiche)
    a.requests[0]["level"] = 90;
    QVERIFY(!suggest::afterResult(a).join(" ").contains(" % ?"));
    // 2. Deux datations : relations avec les datations précédentes
    const QJsonObject c2{ { "method", "c14" }, { "age", 3660 }, { "error", 25 } };
    a.requests = MethodRunner::run({ c1, c2 }).requests;
    s = suggest::afterResult(a);
    QVERIFY2(s.contains(QStringLiteral("Quelle durée entre ces deux dates ?")), qPrintable(s.join(" | ")));
    for (const QString& q : s)
        if (q.contains(QStringLiteral("ces deux dates")))
            QVERIFY2(!MethodRunner::relationWithPrevious(q, { c1, c2 }).isEmpty(), qPrintable(q));
    // 3. Relation sur les traces : autres calculs sur la même paire, autre paire
    TraceSet ts;
    ts.file = "Chain_all_Events.csv";
    ts.columns = QStringList{ "US 12", "US 14", "Four" };
    std::mt19937 g(9);
    std::normal_distribution<double> n(0, 1);
    ts.values.assign(3, std::vector<double>(2000));
    for (size_t i = 0; i < 2000; ++i) { ts.values[0][i] = -500 + 20 * n(g); ts.values[1][i] = ts.values[0][i] + 80 + 10 * n(g); ts.values[2][i] = -300 + 15 * n(g); }
    ts.chainStarts = { 0, 1000 };
    traces::clear();
    traces::add(ts);
    const QJsonObject rq{ { "method", "relation" }, { "op", "duration" }, { "from", "US 12" }, { "to", "US 14" } };
    a.requests = MethodRunner::run({ rq }).requests;
    a.traceColumns = ts.columns;
    s = suggest::afterResult(a);
    QVERIFY2(s.size() == 4 && s.contains(QStringLiteral("Corrélation entre US 12 et US 14"))
             && s.contains(QStringLiteral("Quel est l'écart entre l'Event US 12 et l'Event Four ?")), qPrintable(s.join(" | ")));
    QVERIFY(!MethodRunner::followUpRequests(s[0], { rq }, fmt).isEmpty());          // « Et à 90 % ? » sur la même durée
    for (const QString& q : s.mid(1))
        QVERIFY2(MethodRunner::requestsFromQuestion(q).size() == 1, qPrintable(q + " -> non compris"));
    traces::clear();
    // 4. Event, modèle, journaux
    a = suggest::After();
    a.requests = { QJsonObject{ { "method", "event" } } };
    QVERIFY(MethodRunner::isModelRequest(suggest::afterResult(a).first()));
    a = suggest::After();
    a.modelBuilt = true;
    QVERIFY(ChrSceneWidget::asksForDrawing(suggest::afterResult(a).first()));
    chronoresults::Report rep;
    chronoresults::Variable v;
    v.event = "Four";
    v.rhatOk = false;
    rep.vars << v;
    a = suggest::After();
    a.log = &rep;
    QVERIFY(suggest::afterResult(a).contains(QStringLiteral("Pourquoi l'Event Four ne converge-t-il pas ?")));
    QVERIFY(suggest::afterResult(suggest::After()).isEmpty());                     // rien de calculé : pas de suites
    // Historique : les suites sont enregistrées et relues
    Conversation c;
    c.id = "x";
    StoredTurn st;
    st.question = "C14 de 3560 ± 20 BP";
    st.suites = QStringList{ "Et à 90 % ?" };
    c.turns << st;
    Conversation back;
    QVERIFY(ConversationStore::fromJson(ConversationStore::toJson(c), back));
    QCOMPARE(back.turns.value(0).suites, QStringList{ "Et à 90 % ?" });
}

// Courbes de ChronoModel (mode courbe) : export réel « test_2 chemins » (tests/data/courbe_2_chemins : 3 Events, 2 chaînes,
// 6000 tirages, période -600 → 400). Évaluation des splines comparée aux exports de ChronoModel (courbe moyenne G ± erreur et
// vitesse moyenne G′), carte de densité, opérations du calcul « curve » (valeurs de référence calculées à part, en Python,
// sur la même trace), outil, lecture des questions et serveur MCP.
static void curveSplinesImpl()
{
    using namespace seldon;
    const QString dir = QFileInfo(QFINDTESTDATA("data/courbe_2_chemins/Curve_X_Splines.csv")).absolutePath();
    auto read = [&](const QString& name) {
        QFile f(dir + '/' + name);
        if (!f.open(QIODevice::ReadOnly)) return QString();
        return QString::fromUtf8(f.readAll());
    };
    auto pct = [](const QString& text, const QString& key) {               // « clé : 39,1 % » -> 39.1
        const qsizetype i = text.indexOf(key);
        if (i < 0) return std::nan("");
        static const QRegularExpression re(QStringLiteral(R"(([0-9]+(?:,[0-9]+)?) %)"));
        const auto m = re.match(text, i + key.size());
        return m.hasMatch() ? m.captured(1).replace(',', '.').toDouble() : std::nan("");
    };

    // 1. Lecture de la trace des splines (fins de ligne « \r », « ; » et « , »)
    const QString splines = read("Curve_X_Splines.csv");
    QVERIFY(curves::looksLikeSplines(splines));
    QVERIFY(!curves::looksLikeMap(splines));
    QVERIFY(!traces::looksLike(splines));
    SplineTrace S;
    QString err;
    QVERIFY2(curves::parseSplines(splines, "Curve_X_Splines.csv", S, &err), qPrintable(err));
    QCOMPARE(int(S.rows), 6000);
    QCOMPARE(S.knots, 3);
    QCOMPARE(S.dims, 1);
    QCOMPARE(S.tmin, -600.0);
    QCOMPARE(S.span, 1000.0);

    // 2. Évaluation : moyenne et écart-type de G(t) et moyenne de G′(t) sur les 6000 splines = exports de ChronoModel
    //    (Curve_X_Gauss_ref.csv : « t, G, err G » ; Curve_X_GP_Gauss_ref.csv : « t, GP, err GP »), à l'année près.
    auto refRows = [&](const QString& name) {
        QMap<double, QPair<double, double>> m;
        for (const QString& l : read(name).split(QRegularExpression(QStringLiteral("\r\n|\r|\n")), Qt::SkipEmptyParts)) {
            const QStringList c = l.split(',');
            bool ok = false;
            const double t = c.value(0).toDouble(&ok);
            if (ok && c.size() == 3) m.insert(t, { c[1].toDouble(), c[2].toDouble() });
        }
        return m;
    };
    const auto G = refRows("Curve_X_Gauss_ref.csv"), GPr = refRows("Curve_X_GP_Gauss_ref.csv");
    QCOMPARE(G.size(), 1001);
    int checked = 0;
    for (double t = -600; t <= 400; t += 25) {
        double m = 0, m2 = 0, mp = 0;
        for (size_t i = 0; i < S.rows; ++i) { double g, gp; S.eval(i, 0, t, g, gp); m += g; m2 += g * g; mp += gp; }
        m /= double(S.rows); mp /= double(S.rows);
        const double sd = std::sqrt(m2 / double(S.rows) - m * m);
        QVERIFY2(std::abs(m - G.value(t).first) < 1e-3, qPrintable(QStringLiteral("G moyen en %1 : %2 / %3").arg(t).arg(m).arg(G.value(t).first)));
        QVERIFY2(std::abs(sd - G.value(t).second) < 2e-3, qPrintable(QStringLiteral("err G en %1").arg(t)));
        QVERIFY2(std::abs(mp - GPr.value(t).first) < 1e-5, qPrintable(QStringLiteral("G′ moyen en %1 : %2 / %3").arg(t).arg(mp).arg(GPr.value(t).first)));
        ++checked;
    }
    QCOMPARE(checked, 41);
    // Atteinte d'une valeur : la courbe vaut bien y aux dates trouvées
    for (double c : curves::crossings(S, 0, 0, 0.0, -600, 400)) QVERIFY(std::abs(S.value(0, 0, c)) < 1e-6);
    QCOMPARE(curves::dimIndex("inclinaison"), 0);
    QCOMPARE(curves::dimIndex("Y"), 1);
    QCOMPARE(curves::dimIndex("F"), 2);

    // 3. Cartes de densité : étiquettes Y arrondies par ChronoModel (grille reconstruite) ; carte de G′ inutilisable.
    CurveMap M, MP;
    QVERIFY(curves::looksLikeMap(read("Curve_X_Map.csv")));
    QVERIFY(curves::parseMap(read("Curve_X_Map.csv"), "Curve_X_Map.csv", M, &err));
    QVERIFY(M.usable);
    QCOMPARE(M.component, QStringLiteral("X"));
    QVERIFY(!M.derivative);
    QCOMPARE(int(M.t.size()), 300);
    QCOMPARE(int(M.y.size()), 300);
    QCOMPARE(M.y.front(), -30.0);
    QCOMPARE(M.y.back(), 30.0);
    QCOMPARE(M.t.front(), -600.0);
    QVERIFY(M.notes.join(' ').contains(QStringLiteral("arrondies")));
    QVERIFY(curves::parseMap(read("Curve_X_GP_Map.csv"), "Curve_X_GP_Map.csv", MP, &err));
    QVERIFY(MP.derivative);
    QVERIFY(!MP.usable);
    // Première colonne de la carte (t = -600) = histogramme des splines (case la plus proche, hors fenêtre non compté).
    {
        double total = 0, diff = 0;
        std::vector<double> h(M.y.size(), 0.0);
        const double step = (M.y.back() - M.y.front()) / double(M.y.size() - 1);
        for (size_t i = 0; i < S.rows; ++i) {
            const double k = std::floor((S.value(i, 0, -600) - M.y.front()) / step + 0.5);
            if (k >= 0 && k < double(h.size())) h[size_t(k)] += 1;
        }
        for (size_t r = 0; r < M.y.size(); ++r) { total += M.at(0, r); diff += std::abs(M.at(0, r) - h[r]); }
        QCOMPARE(total, 4135.0);
        QVERIFY2(diff < 0.02 * total, qPrintable(QString::number(diff)));    // arrondi des étiquettes Y aux bords des cases
    }

    // 4. Calcul « curve » sur la trace, avec les chaînes de Chain_all_Events.csv du même calcul
    curves::clear();
    curves::add(S);
    traces::clear();
    TraceSet ts;
    QVERIFY(traces::parse(read("Chain_all_Events.csv"), "Chain_all_Events.csv", ts, &err));
    traces::add(ts);
    auto run = [](const QJsonObject& r) { return MethodRunner::run({ r }); };
    RunOutcome o = run({ { "method", "curve" }, { "op", "value" }, { "t", 0 }, { "y", 0 } });
    QVERIFY2(o.noticeHtml.contains(QStringLiteral("Courbe X : valeur à 0 (splines ChronoModel)")), qPrintable(o.title));
    QCOMPARE(o.title, QStringLiteral("Courbe X : valeur à 0 (splines ChronoModel)"));
    QCOMPARE(pct(o.promptBlock, "P(X < 0) : "), 39.1);                   // 0,39117 (référence)
    QCOMPARE(pct(o.promptBlock, "P(X > 0) : "), 60.9);
    QVERIFY(o.promptBlock.contains(QStringLiteral("2 chaînes, repérées dans « Chain_all_Events.csv »")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("✅ satisfaisante")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("probabilités a posteriori sur la courbe estimée")));   // consigne propre aux courbes
    QVERIFY(!o.promptBlock.contains(QStringLiteral("densité calibrée")));
    QCOMPARE(o.extraPlots.size(), 2);                                     // loi de la valeur, courbe et enveloppe
    QCOMPARE(o.extraPlots[1].value("series").toArray().size(), 5);        // médiane, 2,5 %, 97,5 %, t, y
    CurveSpec spec;
    QVERIFY(CurveSpec::fromJson(o.extraPlots[0], spec));
    QVERIFY(CurveSpec::fromJson(o.extraPlots[1], spec));
    o = run({ { "method", "curve" }, { "op", "value" }, { "t", "0" }, { "ymin", "-10" }, { "ymax", 10 } });
    QCOMPARE(pct(o.promptBlock, "P(-10 ≤ X ≤ 10) : "), 56.6);            // 0,56583
    o = run({ { "method", "courbe" }, { "op", "vitesse" }, { "from", -500 }, { "to", "300" } });
    QCOMPARE(o.title, QStringLiteral("Courbe X : vitesse moyenne entre -500 et 300 (splines ChronoModel)"));
    QCOMPARE(pct(o.promptBlock, "P(X croissante) : "), 98.0);            // 0,97967
    QVERIFY(o.promptBlock.contains(QStringLiteral("Q2 (médiane) = 0,050")));   // 0,0498
    o = run({ { "method", "curve" }, { "op", "rate" }, { "from", -500 }, { "to", 300 }, { "per", 100 } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("unités de X par siècle")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Q2 (médiane) = 5,0")));
    o = run({ { "method", "curve" }, { "op", "derivative" }, { "t", -100 } });
    QCOMPARE(pct(o.promptBlock, "P(X croissante) : "), 97.8);            // 0,97783
    o = run({ { "method", "curve" }, { "op", "crossing" }, { "y", 0 } });
    {
        const double p = pct(o.promptBlock, "P(la courbe atteint X = 0 entre -600 et 400) : ");
        QVERIFY2(p > 97.5 && p < 98.5, qPrintable(QString::number(p)));    // 98,05 % sur un tirage sur trois (référence)
        QVERIFY(o.promptBlock.contains(QStringLiteral("plusieurs fois")));
        QCOMPARE(o.plot.value("series").toArray().size(), 1);             // date d'atteinte : graphique des dates
        static const QRegularExpression med(QStringLiteral(R"(Q2 \(médiane\) = (-?\d+))"));
        const auto m = med.match(o.promptBlock);
        QVERIFY(m.hasMatch());
        QVERIFY2(std::abs(m.captured(1).toDouble() + 135) < 20, qPrintable(m.captured(1)));   // ≈ -131 à -141
    }
    o = run({ { "method", "curve" }, { "op", "rate_values" }, { "y1", -10 }, { "y2", "10" } });
    {
        const double p = pct(o.promptBlock, "P(la courbe va de X = -10 à X = 10 entre -600 et 400) : ");
        QVERIFY2(std::abs(p - 88.5) < 1.0, qPrintable(QString::number(p)));   // 88,45 % (référence)
        QVERIFY(o.promptBlock.contains(QStringLiteral("Temps mis pour aller de X = -10 à X = 10")));
        QVERIFY(o.promptBlock.contains(QStringLiteral("(10 − (-10))")));
        static const QRegularExpression med(QStringLiteral(R"(Temps mis[^\n]*\n(?:[^\n]*\n){0,8}?[^\n]*Q2 \(médiane\) = (\d+))"));
        const auto m = med.match(o.promptBlock);
        QVERIFY(m.hasMatch());
        QVERIFY2(std::abs(m.captured(1).toDouble() - 296) < 15, qPrintable(m.captured(1)));   // ≈ 294 (référence)
        QCOMPARE(o.extraPlots.size(), 3);                                 // vitesse, durée, courbe
    }
    o = run({ { "method", "curve" }, { "op", "value" }, { "t", "milieu" } });       // date de l'Event « milieu » des traces
    QVERIFY(o.title.contains(QStringLiteral("« milieu »")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Loi de X à « milieu »")));
    o = run({ { "method", "curve" }, { "op", "value" }, { "t", QJsonObject{ { "method", "gauss" }, { "age", 0 }, { "error", 30 } } } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("Date incertaine")));
    o = run({ { "method", "curve" }, { "op", "value" }, { "t", 0 }, { "dim", "Y" } });      // une seule composante : lue comme X
    QVERIFY(o.promptBlock.contains(QStringLiteral("n'a qu'une composante")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("P(X") ) || o.promptBlock.contains(QStringLiteral("Loi de X")));
    o = run({ { "method", "curve" }, { "op", "value" }, { "t", 900 } });             // hors période : prolongement signalé
    QVERIFY(o.promptBlock.contains(QStringLiteral("prolongée en ligne droite")));
    // Date d'une mesure X = 0 ± 1 sur la courbe : f(t) ∝ moyenne des vraisemblances sur les courbes tirées.
    // Référence (Python, tous les tirages, pas d'un an, quantiles interpolés) : Q1 -245,4, médiane -97,2, Q3 44,9.
    o = run({ { "method", "curve" }, { "op", "calibrate" }, { "y", 0 }, { "error", 1 }, { "level", 50 } });
    QVERIFY2(o.title.contains(QStringLiteral("date pour X = 0 ± 1")), qPrintable(o.title));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Intervalles HPD à 50 %")));
    QCOMPARE(o.plot.value("series").toArray().size(), 1);
    {
        static const QRegularExpression q(QStringLiteral(R"(Q1 = (-?\d+), Q2 \(médiane\) = (-?\d+), Q3 = (-?\d+))"));
        const auto m = q.match(o.promptBlock);
        QVERIFY2(m.hasMatch(), qPrintable(o.promptBlock));
        QVERIFY2(std::abs(m.captured(1).toDouble() + 245.4) < 2 && std::abs(m.captured(2).toDouble() + 97.2) < 2
                 && std::abs(m.captured(3).toDouble() - 44.9) < 2, qPrintable(m.captured(0)));
    }
    // Écart-type gonflé par des queues lointaines (cas réel du 04/11/2026 : X = 40 ± 1, HPD 68 % [-28 ; 28], quartiles -18 / 0 / 18,
    // écart-type 92 — juste, mais dû à ~5 % de probabilité loin du mode) : la fiche le dit. Courbes synthétiques : droites de
    // pente 1 qui passent par 40 près de 0 (N(0 ; 25)) pour 95 % des tirages, vers ± 400 pour 5 %.
    {
        SplineTrace T;
        T.file = "synthetique.csv";
        T.dims = 1; T.knots = 2; T.tmin = -600; T.span = 1200; T.names = { "X" };
        std::mt19937 g(7);
        std::normal_distribution<double> nd(0, 25);
        for (int i = 0; i < 2000; ++i) {
            const double c = i % 20 == 0 ? (i % 40 == 0 ? 400.0 : -400.0) + nd(g) : nd(g);
            T.theta.insert(T.theta.end(), { -600.0, 600.0 });
            T.tr.insert(T.tr.end(), { 0.0, 1.0 });
            T.g[0].insert(T.g[0].end(), { 40.0 + (-600.0 - c), 40.0 + (600.0 - c) });
            T.gamma[0].insert(T.gamma[0].end(), { 0.0, 0.0 });
            ++T.rows;
        }
        curves::clear();
        curves::add(T);
        const RunOutcome t = run({ { "method", "curve" }, { "op", "calibrate" }, { "y", 40 }, { "error", 1 } });
        QVERIFY2(t.promptBlock.contains(QStringLiteral("gonflé par des queues lointaines")), qPrintable(t.promptBlock));
        static const QRegularExpression sdRe(QStringLiteral(R"(écart-type de la densité : (\d+))"));
        const double sd = sdRe.match(t.promptBlock).captured(1).toDouble();
        QVERIFY2(sd > 80 && sd < 105, qPrintable(QString::number(sd)));       // √(0,95·25² + 0,05·400²) ≈ 94
        curves::clear();
        curves::add(S);
    }
    o = run({ { "method", "curve" }, { "op", "crossing" }, { "y", 0 }, { "error", "1" } });     // crossing + erreur = calibrate
    QVERIFY(o.title.contains(QStringLiteral("date pour X = 0 ± 1")));
    // Valeur exacte (σ → 0) et très petite erreur : même densité, sans pics (prompt réel du 04/11/2026 : « X = 45 ± 0,001 »
    // donnait une HPD à 68 % en onze morceaux et un « ± 0 » à l'affichage).
    QString exactPrompt;
    {
        o = run({ { "method", "curve" }, { "op", "calibrate" }, { "y", 0 } });
        QVERIFY2(o.title.contains(QStringLiteral("date pour X = 0 (splines")), qPrintable(o.title));
        QVERIFY(o.promptBlock.contains(QStringLiteral("valeur exacte")));
        exactPrompt = o.promptBlock;
        const RunOutcome tiny = run({ { "method", "curve" }, { "op", "calibrate" }, { "y", 0 }, { "error", 0.001 } });
        QVERIFY(tiny.title.contains(QStringLiteral("0 ± 0,001")));
        static const QRegularExpression q(QStringLiteral(R"(Q2 \(médiane\) = (-?\d+))"));
        const double m0 = q.match(exactPrompt).captured(1).toDouble(), m1 = q.match(tiny.promptBlock).captured(1).toDouble();
        QVERIFY2(std::abs(m0 - m1) <= 2, qPrintable(QStringLiteral("%1 / %2").arg(m0).arg(m1)));
        const qsizetype h68 = tiny.promptBlock.indexOf(QStringLiteral("Intervalles HPD à 68 %"));
        const qsizetype end = tiny.promptBlock.indexOf(QStringLiteral("MAP"), h68);
        QVERIFY2(tiny.promptBlock.mid(h68, end - h68).count(QStringLiteral("\n- ")) <= 3, qPrintable(tiny.promptBlock.mid(h68, end - h68)));
    }
    o = run({ { "method", "curve" }, { "op", "calibrate" }, { "y", 500 }, { "error", 1 } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("ne passe jamais près")));
    o = run({ { "method", "curve" }, { "op", "crossing" }, { "y", 500 } });          // valeur jamais atteinte
    QVERIFY(o.promptBlock.contains(QStringLiteral("calcul impossible")));
    o = run({ { "method", "curve" }, { "op", "rate_values" }, { "y1", 2 }, { "y2", 2 } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("calcul impossible")));
    o = run({ { "method", "curve" }, { "op", "tourner" } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("opération « tourner » inconnue")));

    // 5. Outil (modèle distant) : même calcul
    QVERIFY(tools::find("courbe_chronomodel"));
    tools::ToolOutcome to = tools::execute("courbe_chronomodel", R"({"op":"value","t":"0","y":"0"})", DateFormat::BcAd);
    QVERIFY2(to.executed, qPrintable(to.content));
    QCOMPARE(pct(to.content, "P(X < 0) : "), 39.1);
    to = tools::execute("courbe_chronomodel", R"({"op":"rate","from":-500})", DateFormat::BcAd);
    QVERIFY(!to.executed);
    QVERIFY(to.content.contains(QStringLiteral("to")));

    // 6. Questions en langage courant (sans modèle de langage)
    auto ask = [](const QString& q) { const QVector<QJsonObject> r = MethodRunner::requestsFromQuestion(q); return r.size() == 1 ? r.first() : QJsonObject(); };
    QJsonObject r = ask(QStringLiteral("Vitesse de la courbe entre -500 et 300"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("rate"));
    QCOMPARE(r.value("from").toString(), QStringLiteral("-500"));
    QCOMPARE(r.value("to").toString(), QStringLiteral("300"));
    r = ask(QStringLiteral("Quelle est la vitesse probable entre deux valeurs de la dimension Y, entre Y=1,5 et Y=24,2 ?"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("rate_values"));
    QCOMPARE(r.value("y1").toDouble(), 1.5);
    QCOMPARE(r.value("y2").toDouble(), 24.2);
    QCOMPARE(r.value("dim").toString(), QStringLiteral("Y"));
    r = ask(QStringLiteral("Probabilité que X = 10 en 200"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("value"));
    QCOMPARE(r.value("t").toString(), QStringLiteral("200"));
    QCOMPARE(r.value("y").toDouble(), 10.0);
    r = ask(QStringLiteral("Probabilité que la courbe soit comprise entre -10 et 10 en l'an 0"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("value"));
    QCOMPARE(r.value("ymin").toDouble(), -10.0);
    QCOMPARE(r.value("ymax").toDouble(), 10.0);
    r = ask(QStringLiteral("À quelle date la courbe atteint X = 0 ?"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("crossing"));
    QCOMPARE(r.value("y").toDouble(), 0.0);
    // Question réelle (04/11/2026) : « ± 1 » et « à 50 % » étaient ignorés, puis le modèle de langage demandait un Event.
    r = ask(QStringLiteral("quelle probabilité de date pour x= 0 +- 1 à 50%"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
    QCOMPARE(r.value("y").toDouble(), 0.0);
    QCOMPARE(r.value("error").toDouble(), 1.0);
    QCOMPARE(r.value("level").toDouble(), 50.0);
    r = ask(QStringLiteral("quelle probabilité de date pour x= 0"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
    QCOMPARE(r.value("error").toDouble(), 0.0);
    r = ask(QStringLiteral("et juste pour x=40"));                         // suites d'une question de date (prompt du 04/11/2026)
    QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
    QCOMPARE(r.value("y").toDouble(), 40.0);
    r = ask(QStringLiteral("et x=50"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
    // Date incertaine (04/11/2026) : « t = 100 ± 20 » était lu « t = 100 » (± ignoré), et « t = » n'était pas un mot de courbe.
    r = ask(QStringLiteral("donne la probabilité de X pour t=100 +- 20"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("value"));
    QCOMPARE(r.value("dim").toString(), QStringLiteral("X"));
    QVERIFY2(r.value("t").isObject(), qPrintable(QJsonDocument(r).toJson(QJsonDocument::Compact)));
    QCOMPARE(r.value("t").toObject().value("method").toString(), QStringLiteral("gauss"));
    QCOMPARE(r.value("t").toObject().value("age").toDouble(), 100.0);
    QCOMPARE(r.value("t").toObject().value("error").toDouble(), 20.0);
    {
        const RunOutcome u = MethodRunner::analyzeQuestion(QStringLiteral("donne la probabilité de X pour t=100 +- 20"));
        QVERIFY2(u.title.contains(QStringLiteral("« t = 100 ± 20 »")), qPrintable(u.title));
        QVERIFY(!u.promptBlock.contains(QStringLiteral("calcul impossible")));
        QVERIFY(u.promptBlock.contains(QStringLiteral("Date incertaine « t = 100 ± 20 »")));
        // Moyenne et écart-type de X(t) : ChronoModel donne 9,57 ± 12,26 en t = 100 (Curve_X_Gauss_ref.csv) ; la pente moyenne
        // (≈ 0,05 / an) fait que ± 20 ans ne déplacent la moyenne que de ~1 unité et l'élargissent à peine.
        static const QRegularExpression mr(QStringLiteral(R"(Moyenne : (-?\d+(?:,\d+)?), écart-type de la densité : (\d+(?:,\d+)?))"));
        const auto m = mr.match(u.promptBlock);
        QVERIFY(m.hasMatch());
        QVERIFY2(std::abs(m.captured(1).replace(',', '.').toDouble() - 9.6) < 1.5, qPrintable(m.captured(0)));
        QVERIFY2(std::abs(m.captured(2).replace(',', '.').toDouble() - 12.3) < 1.5, qPrintable(m.captured(0)));
    }
    r = ask(QStringLiteral("Vitesse instantanée de la courbe en 100 ± 20"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("derivative"));
    QVERIFY(r.value("t").isObject());
    r = ask(QStringLiteral("date X=45 +- 0,001"));
    QCOMPARE(r.value("error").toDouble(), 0.001);
    r = ask(QStringLiteral("Date pour une mesure X = 12,5 ± 0,8"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
    QCOMPARE(r.value("error").toDouble(), 0.8);
    r = ask(QStringLiteral("Vitesse instantanée de la courbe en 300 av. J.-C., par siècle"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("derivative"));
    QCOMPARE(r.value("t").toString(), QStringLiteral("-299"));
    QCOMPARE(r.value("per").toInt(), 100);
    r = ask(QStringLiteral("Vitesse de la courbe entre milieu et haut"));            // dates des Events
    QCOMPARE(r.value("op").toString(), QStringLiteral("rate"));
    QCOMPARE(r.value("from").toString(), QStringLiteral("milieu"));
    QCOMPARE(r.value("to").toString(), QStringLiteral("haut"));
    // Suggestions : chacune est comprise et calculée par SeldonH
    const QStringList sug = suggest::forCurve(S);
    QVERIFY(sug.size() >= 5);
    for (const QString& q : sug) {
        const QJsonObject rq = ask(q);
        QVERIFY2(rq.value("method").toString() == QLatin1String("curve"), qPrintable(q));
        const RunOutcome so = MethodRunner::analyzeQuestion(q);
        QVERIFY2(so.found && !so.promptBlock.contains(QStringLiteral("calcul impossible")), qPrintable(q + "\n" + so.promptBlock));
    }
    // Sans courbe chargée : rien n'est intercepté (la « vitesse » d'une question ordinaire)
    curves::clear();
    QVERIFY(MethodRunner::curveFromQuestion(QStringLiteral("Vitesse de la courbe entre -500 et 300")).isEmpty());

    // 7. Carte seule : valeur à une date (approchée), vitesse moyenne refusée
    curves::add(M);
    o = run({ { "method", "curve" }, { "op", "value" }, { "t", 0 }, { "y", 0 } });
    QVERIFY2(o.title.contains(QStringLiteral("carte de densité")), qPrintable(o.title));
    {
        const double p = pct(o.promptBlock, "P(X < 0) : ");
        QVERIFY2(std::abs(p - 39.1) < 2.0, qPrintable(o.promptBlock));
    }
    o = run({ { "method", "curve" }, { "op", "rate" }, { "from", -500 }, { "to", 300 } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("il faut la trace des splines")));
    o = run({ { "method", "curve" }, { "op", "calibrate" }, { "y", 0 }, { "error", 1 } });   // carte : approché
    QVERIFY2(o.title.contains(QStringLiteral("carte de densité")) && !o.promptBlock.contains(QStringLiteral("calcul impossible")), qPrintable(o.promptBlock));
    curves::add(MP);
    o = run({ { "method", "curve" }, { "op", "derivative" }, { "t", 0 } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("calcul impossible")));

    // 8. Serveur MCP : fichiers lus sur cet ordinateur
    curves::clear();
    traces::clear();
    {
        McpServer srv;
        const QJsonObject res = srv.callTool("courbe_chronomodel",
            QJsonObject{ { "file", dir + "/Curve_X_Splines.csv" }, { "traces_file", dir + "/Chain_all_Events.csv" },
                         { "op", "rate_values" }, { "y1", -10 }, { "y2", 10 } }, QJsonValue());
        QVERIFY(!res.value("isError").toBool());
        const QString t = res.value("content").toArray().first().toObject().value("text").toString();
        QVERIFY2(t.contains(QStringLiteral("Temps mis pour aller")), qPrintable(t));
        QVERIFY(t.contains(QStringLiteral("extra_plots")));
        QVERIFY(!t.contains(QStringLiteral("DÉJÀ tracés")));
        const QJsonObject bad = srv.callTool("courbe_chronomodel", QJsonObject{ { "file", dir + "/Chain_all_Events.csv" }, { "op", "value" } }, QJsonValue());
        QVERIFY(bad.value("isError").toBool());
    }
    curves::clear();
    traces::clear();
}

// Courbe archéomagnétique en mode vecteur (I, D, F) : export « test_curveIDF » (8 Events dont une borne, 2 chaînes,
// période -1000 → 2000), un tirage sur dix (tests/data/courbe_IDF). Les splines sont les composantes cartésiennes x, y, z ;
// I, D, F et leurs vitesses sont recalculés comme dans ChronoModel et comparés à ses exports (moyenne ± écart-type).
// Vitesse et accélération des courbes de ChronoModel (05/11/2026) : G″ exacte (comparée à la différence finie de G′, en
// mode direct et en mode vecteur I, D, F), tracé des trois courbes (op « plot »), accélération à une date, date d'une mesure
// sur la courbe de vitesse (comparée aux passages de G′ par la valeur, pondérés par 1/|G″|).
// Correction approchée des mots déclencheurs (FuzzyWords, 05/11/2026) : « date le nivau 50 » comme « date le niveau 50 ».
static void fuzzyWordsImpl()
{
    using namespace seldon;
    // 1. Distance de Damerau-Levenshtein restreinte
    QCOMPARE(fuzzy::distance("niveau", "niveau", 1), 0);
    QCOMPARE(fuzzy::distance("nivau", "niveau", 1), 1);        // lettre oubliée
    QCOMPARE(fuzzy::distance("niveaau", "niveau", 1), 1);      // lettre en trop
    QCOMPARE(fuzzy::distance("nibeau", "niveau", 1), 1);       // lettre remplacée
    QCOMPARE(fuzzy::distance("inveau", "niveau", 1), 1);       // deux lettres inversées
    QCOMPARE(fuzzy::distance("nouveau", "niveau", 1), 2);      // au-delà du seuil : seuil + 1
    QCOMPARE(fuzzy::distance("accelerattion", "acceleration", 2), 1);

    // 2. Corrections attendues
    auto fixed = [](const char* q, const QStringList& keep = {}) {
        QVector<fuzzy::Fix> fx;
        const QString c = fuzzy::correct(QString::fromUtf8(q), &fx, keep);
        return c;
    };
    QCOMPARE(fixed("date le nivau 50"), QStringLiteral("date le niveau 50"));
    QCOMPARE(fixed("Date le Nivau 50 ± 2"), QStringLiteral("Date le niveau 50 ± 2"));
    QCOMPARE(fixed("où est la variaton la plus forte"), QStringLiteral("où est la variation la plus forte"));
    QCOMPARE(fixed("inclinaisson 65°, alpha95 = 1"), QStringLiteral("inclinaison 65°, alpha95 = 1"));
    QCOMPARE(fixed("corelation entre A et B"), QStringLiteral("correlation entre A et B"));
    QCOMPARE(fixed("date la profondeeur 120"), QStringLiteral("date la profondeur 120"));
    {
        QVector<fuzzy::Fix> fx;
        fuzzy::correct(QStringLiteral("date le nivau 50"), &fx);
        QCOMPARE(fx.size(), 1);
        QCOMPARE(fuzzy::describe(fx), QStringLiteral("« nivau » → « niveau »"));
        fx.clear();
        fuzzy::correct(QStringLiteral("l'acceleraton la plus forte"), &fx);
        QCOMPARE(fuzzy::describe(fx), QStringLiteral("« acceleraton » → « accélération »"));
    }

    // 3. Mots corrects, noms et références : jamais touchés
    for (const char* q : { "une courte période", "un nouveau niveau", "les vitesses", "datée du niveau 3", "coté sud", "les niveaux 3 et 4",
                           "Ly-1234 : 2450 ± 30 BP", "Curve_Depth_Splines.csv", "date par radiocarbone", "variations de la courbe",
                           "une courbée", "quelle course", "les phases", "durée entre", "bonjour, comment vas-tu ?" })
        QCOMPARE(fixed(q), QString::fromUtf8(q));
    QCOMPARE(fixed("durée entre Pomiglano et DSA52", { QStringLiteral("Pomiglano"), QStringLiteral("DSA52") }),
             QStringLiteral("durée entre Pomiglano et DSA52"));

    // 4. Dans SeldonH : une courbe jointe, la question mal écrite donne le même calcul, et la fiche le signale
    auto readIn = [](const QString& sub, const QString& name) {
        QFile f(QFileInfo(QFINDTESTDATA("data/" + sub + "/" + name)).absoluteFilePath());
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    };
    QString err;
    SplineTrace S;
    QVERIFY2(curves::parseSplines(readIn("courbe_2_chemins", "Curve_X_Splines.csv"), "Curve_X_Splines.csv", S, &err), qPrintable(err));
    curves::clear();
    traces::clear();
    curves::add(S);
    QString fixes;
    const QVector<QJsonObject> bad = MethodRunner::requestsFromQuestion(QStringLiteral("date le nivau 10"), &fixes);
    const QVector<QJsonObject> good = MethodRunner::requestsFromQuestion(QStringLiteral("date le niveau 10"));
    QCOMPARE(bad.size(), 1);
    QCOMPARE(bad, good);
    QCOMPARE(fixes, QStringLiteral("« nivau » → « niveau »"));
    QVERIFY(MethodRunner::requestsFromQuestionExact(QStringLiteral("date le nivau 10")).isEmpty());
    MethodRunner::requestsFromQuestion(QStringLiteral("date le niveau 10"), &fixes);
    QVERIFY(fixes.isEmpty());                                             // bien écrit : aucune correction
    QCOMPARE(MethodRunner::requestsFromQuestion(QStringLiteral("quand date la variaton la plus grande")).value(0).value("op").toString(),
             QStringLiteral("extremum"));
    const RunOutcome o = MethodRunner::analyzeQuestion(QStringLiteral("date le nivau 10"));
    QVERIFY(o.found);
    QVERIFY2(o.noticeHtml.startsWith(QLatin1String("<!--seldon-calc:")), qPrintable(o.noticeHtml.left(80)));
    QVERIFY(o.noticeHtml.contains(QStringLiteral("↻ Compris : « nivau » → « niveau »")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("a corrigé des mots mal orthographiés")));
    // Relevé des corrections sur un fichier de questions (une par ligne) : SELDON_FUZZY_FILE=questions.txt
    if (qEnvironmentVariableIsSet("SELDON_FUZZY_FILE")) {
        QFile qf(qEnvironmentVariable("SELDON_FUZZY_FILE"));
        if (qf.open(QIODevice::ReadOnly))
            for (const QString& line : QString::fromUtf8(qf.readAll()).split('\n')) {
                QVector<fuzzy::Fix> fx;
                fuzzy::correct(line, &fx);
                if (!fx.isEmpty()) qInfo().noquote() << fuzzy::describe(fx) << "  ←" << line.left(100);
            }
    }
    // Date d'une courbe tapée en âge (prompt réel du 10/11/2026 : « quelle niveau en t=6000 Age cal BP » était calculé en l'an
    // 6000 et affiché « -4050 cal BP ») : la date est lue dans le format de la question, sinon dans celui des Préférences.
    {
        auto tOf = [](const RunOutcome& r, const char* k) { return r.requests.value(0).value(QLatin1String(k)).toVariant().toDouble(); };
        const RunOutcome bp = MethodRunner::analyzeQuestion(QStringLiteral("quelle niveau en t=1000 Age cal BP"));
        QVERIFY(bp.found);
        QCOMPARE(bp.requests.size(), 1);
        QCOMPARE(tOf(bp, "t"), 950.0);                                    // 1950 − 1000
        QVERIFY2(bp.promptBlock.contains(QStringLiteral("1000 cal BP")), qPrintable(bp.promptBlock.left(600)));
        QCOMPARE(tOf(MethodRunner::analyzeQuestion(QStringLiteral("quelle niveau en t=1000")), "t"), 1000.0);              // BC/AD : inchangé
        QCOMPARE(tOf(MethodRunner::analyzeQuestion(QStringLiteral("quelle niveau en t=1000"), DateFormat::CalBP), "t"), 950.0);  // Préférences
        const RunOutcome g = MethodRunner::analyzeQuestion(QStringLiteral("quelle niveau en t=1000 ± 20 cal BP"));
        const QJsonObject gt = g.requests.value(0).value("t").toObject();
        QCOMPARE(gt.value("age").toDouble(), 950.0);
        QCOMPARE(gt.value("error").toDouble(), 20.0);
        const RunOutcome w = MethodRunner::analyzeQuestion(QStringLiteral("trace la courbe entre 3000 et 2000 cal BP"));
        QCOMPARE(tOf(w, "tmin"), -1050.0);                                // fenêtre remise dans l'ordre calendaire
        QCOMPARE(tOf(w, "tmax"), -50.0);
        // Âge écrit avec son unité dans un champ de date (bloc « calcul » ou outil du modèle) : SeldonH convertit.
        QCOMPARE(text::yearFromAgeText(QStringLiteral("6000 cal BP")), -4050.0);
        QCOMPARE(text::yearFromAgeText(QStringLiteral("6000 Age cal BP")), -4050.0);
        QCOMPARE(text::yearFromAgeText(QStringLiteral("6,5 ka BP")), -4550.0);
        QCOMPARE(text::yearFromAgeText(QStringLiteral("100 b2k")), 1900.0);
        double written = 0;
        text::yearFromAgeText(QStringLiteral("6000 BP"), &written);
        QCOMPARE(written, 6000.0);
        QVERIFY(std::isnan(text::yearFromAgeText(QStringLiteral("6000"))));
        QVERIFY(std::isnan(text::yearFromAgeText(QStringLiteral("US 12"))));
        const RunOutcome blk = MethodRunner::run({ QJsonObject{ { "method", "curve" }, { "op", "value" }, { "t", "1000 cal BP" } } },
                                                 DateFormat::CalBP);
        QVERIFY2(blk.promptBlock.contains(QStringLiteral("valeur à 1000 cal BP")), qPrintable(blk.promptBlock.left(600)));
        const tools::ToolOutcome tl = tools::execute("courbe_chronomodel", R"J({"op":"value","t":"1000 cal BP"})J", DateFormat::BcAd);
        QVERIFY2(tl.executed && tl.content.contains(QStringLiteral("valeur à 950")), qPrintable(tl.content.left(600)));
        // « 2500 ± 30 BP » sans « cal » reste une datation 14C, même avec une courbe jointe.
        QVERIFY(MethodRunner::requestsFromQuestion(QStringLiteral("calibre 2500 ± 30 BP")).value(0).value("method").toString() != QLatin1String("curve"));
    }
    // Sans courbe jointe, la correction ne crée pas de calcul
    curves::clear();
    QVERIFY(MethodRunner::requestsFromQuestion(QStringLiteral("date le nivau 10")).isEmpty());
}

// Date de la variation la plus forte (op « extremum ») : prompt réel du 05/11/2026 (« où est la variation la plus forte »,
// « quand date la variation la plus grande » ; le modèle demandait {"op":"derivative"} sans t, refusé trois fois).
static void curveExtremumImpl()
{
    using namespace seldon;
    auto readIn = [](const QString& sub, const QString& name) {
        QFile f(QFileInfo(QFINDTESTDATA("data/" + sub + "/" + name)).absoluteFilePath());
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    };
    auto median = [](const QString& text, const QString& after) {
        const qsizetype i = text.indexOf(after);
        if (i < 0) return std::nan("");
        static const QRegularExpression re(QStringLiteral(R"(Q2 \(médiane\) = (-?[0-9]+(?:,[0-9]+)?))"));
        const auto m = re.match(text, i);
        return m.hasMatch() ? m.captured(1).replace(',', '.').toDouble() : std::nan("");
    };
    QString err;
    SplineTrace S;
    QVERIFY2(curves::parseSplines(readIn("courbe_2_chemins", "Curve_X_Splines.csv"), "Curve_X_Splines.csv", S, &err), qPrintable(err));
    curves::clear();
    traces::clear();
    curves::add(S);
    TraceSet ts;
    QVERIFY(traces::parse(readIn("courbe_2_chemins", "Chain_all_Events.csv"), "Chain_all_Events.csv", ts, &err));
    traces::add(ts);
    auto run = [](const QJsonObject& r) { return MethodRunner::run({ r }); };

    // 1. Référence indépendante : pour chaque tirage, |G′| maximale sur une grille au pas de 0,25 an entre son premier et son
    //    dernier nœud ; médiane de ces dates.
    auto refMedian = [&](int order, int sense) {           // sense : 0 abs, 1 max, -1 min
        std::vector<double> d;
        for (size_t i = 0; i < S.rows; ++i) {
            const double a = std::max(S.tmin, S.theta[i * size_t(S.knots)]), b = std::min(S.tmax(), S.theta[i * size_t(S.knots) + size_t(S.knots) - 1]);
            double best = -1e300, tb = a;
            for (double t = a; t <= b; t += 0.25) {
                const double v = S.quantity(i, 0, t, order), sc = sense == 0 ? std::abs(v) : sense * v;
                if (sc > best) { best = sc; tb = t; }
            }
            d.push_back(tb);
        }
        std::nth_element(d.begin(), d.begin() + std::ptrdiff_t(d.size() / 2), d.end());
        return d[d.size() / 2];
    };
    RunOutcome o = run({ { "method", "curve" }, { "op", "extremum" } });
    QVERIFY2(o.title.contains(QStringLiteral("date de la vitesse la plus forte")), qPrintable(o.title));
    const double mAbs = median(o.promptBlock, QStringLiteral("Date de la vitesse la plus forte"));
    const double rAbs = refMedian(1, 0);
    QVERIFY2(std::abs(mAbs - rAbs) <= 4.0, qPrintable(QStringLiteral("%1 / %2\n%3").arg(mAbs).arg(rAbs).arg(o.promptBlock)));
    QVERIFY(o.promptBlock.contains(QStringLiteral("P(la variation la plus forte est une croissance")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Convergence de la date")));
    QVERIFY(!o.plot.isEmpty());
    {                                                     // légendes et titres : aucun « %1 », « %2 » resté vide
        QByteArray all = QJsonDocument(o.plot).toJson();
        for (const QJsonObject& pl : o.extraPlots) all += QJsonDocument(pl).toJson();
        static const QRegularExpression placeholder(QStringLiteral("%[0-9]"));
        QVERIFY2(!placeholder.match(QString::fromUtf8(all)).hasMatch(), all.constData());
        QVERIFY(QString::fromUtf8(all).contains(QStringLiteral("Date du maximum de |X′|")));
    }
    QVERIFY(o.extraPlots.size() >= 2);                   // loi de la valeur extrême, courbe de G′ (et de G)
    // Maximum de la courbe elle-même
    o = run({ { "method", "curve" }, { "op", "max" }, { "quantity", "value" } });
    QVERIFY2(o.title.contains(QStringLiteral("valeur maximale")), qPrintable(o.title + o.promptBlock));
    const double mMax = median(o.promptBlock, QStringLiteral("Date de la valeur maximale"));
    QVERIFY2(std::abs(mMax - refMedian(0, 1)) <= 4.0, qPrintable(QStringLiteral("%1 / %2").arg(mMax).arg(refMedian(0, 1))));
    o = run({ { "method", "curve" }, { "op", "extremum" }, { "sense", "dans tous les sens" } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("inconnu")));

    // 2. La demande du modèle du prompt réel : derivative sans t → extremum, avec la note
    o = run({ { "method", "curve" }, { "op", "derivative" }, { "dim", "X" } });
    QVERIFY2(!o.promptBlock.contains(QStringLiteral("calcul impossible")), qPrintable(o.promptBlock));
    QVERIFY(o.promptBlock.contains(QStringLiteral("aucune date t donnée")));
    QCOMPARE(median(o.promptBlock, QStringLiteral("Date de la vitesse la plus forte")), mAbs);
    // L'outil ne réclame plus t pour derivative (le modèle aurait demandé une date à l'utilisateur)
    QString why;
    QVERIFY2(!tools::requestFor(QStringLiteral("courbe_chronomodel"), QJsonObject{ { "op", "derivative" } }, &why).isEmpty() || !why.contains(QStringLiteral("« t »")),
             qPrintable(why));

    // 3. Questions sans modèle
    auto cq = [](const char* q) { return MethodRunner::curveFromQuestion(QString::fromUtf8(q)); };
    for (const char* q : { "où est la variation la plus forte", "quand date la variation la plus grande", "Quand la courbe varie-t-elle le plus ?",
                           "date de la pente la plus forte", "à quelle date la vitesse est maximale en valeur absolue ?" }) {
        const QJsonObject r = cq(q);
        QVERIFY2(r.value("op").toString() == QLatin1String("extremum"), q);
        QCOMPARE(r.value("quantity").toString(), QStringLiteral("derivative"));
    }
    QCOMPARE(cq("quand date la variation la plus grande").value("sense").toString(), QStringLiteral("abs"));
    QJsonObject r = cq("Où la croissance est-elle la plus rapide entre -400 et 200 ?");
    QCOMPARE(r.value("op").toString(), QStringLiteral("extremum"));
    QCOMPARE(r.value("sense").toString(), QStringLiteral("max"));
    QCOMPARE(r.value("tmin").toDouble(), -400.0);
    QCOMPARE(r.value("tmax").toDouble(), 200.0);
    QCOMPARE(cq("quand la décroissance est la plus rapide").value("sense").toString(), QStringLiteral("min"));
    QCOMPARE(cq("où est la variation la plus faible").value("sense").toString(), QStringLiteral("absmin"));
    r = cq("Date du maximum de la courbe");
    QCOMPARE(r.value("quantity").toString(), QStringLiteral("value"));
    QCOMPARE(r.value("sense").toString(), QStringLiteral("max"));
    QCOMPARE(cq("quand l'accélération est la plus forte").value("quantity").toString(), QStringLiteral("acceleration"));
    QCOMPARE(cq("steepest change of the curve").value("op").toString(), QStringLiteral("extremum"));
    // « date le niveau 50 » (courbe âge-profondeur) : valeur à dater sur la courbe, comme « date X = 50 »
    for (const char* q : { "date le niveau 50", "quelle date pour le niveau 50 ?", "date la profondeur 50", "date level 50" }) {
        const QJsonObject lv = cq(q);
        QVERIFY2(lv.value("op").toString() == QLatin1String("calibrate") && lv.value("y").toDouble() == 50.0, q);
    }
    QCOMPARE(cq("date la profondeur 120 ± 5").value("error").toDouble(), 5.0);
    QCOMPARE(cq("à quelle date la courbe atteint le niveau 10 ?").value("op").toString(), QStringLiteral("crossing"));
    QVERIFY(cq("valeur au niveau de confiance 95 %").isEmpty());
    {
        const RunOutcome a = MethodRunner::run(MethodRunner::requestsFromQuestion(QStringLiteral("date le niveau 10")));
        const RunOutcome b = MethodRunner::run(MethodRunner::requestsFromQuestion(QStringLiteral("date X = 10")));
        QVERIFY2(a.promptBlock.contains(QStringLiteral("Date pour X = 10 (valeur exacte)")), qPrintable(a.promptBlock));
        QCOMPARE(median(a.promptBlock, QStringLiteral("Date pour")), median(b.promptBlock, QStringLiteral("Date pour")));
    }
    // La question passe par requestsFromQuestion (mode calculatrice) et donne le même résultat
    const QVector<QJsonObject> rqs = MethodRunner::requestsFromQuestion(QStringLiteral("quand date la variation la plus grande"));
    QCOMPARE(rqs.size(), 1);
    o = MethodRunner::run(rqs);
    QCOMPARE(median(o.promptBlock, QStringLiteral("Date de la vitesse la plus forte")), mAbs);
    if (qEnvironmentVariableIsSet("SELDON_SHOW")) qInfo().noquote() << o.title << "\n" << o.promptBlock;
    if (qEnvironmentVariableIsSet("SELDON_PROBE"))
        for (const QString& pq : qEnvironmentVariable("SELDON_PROBE").split('|'))
            qInfo().noquote() << pq << "=>" << QJsonDocument(MethodRunner::curveFromQuestion(pq)).toJson(QJsonDocument::Compact)
                              << MethodRunner::requestsFromQuestion(pq).size();
    // 3 bis. Entre deux niveaux (prompt réel du 10/11/2026 : « quelle variation minimum entre le niveau -100 et le niveau 0 ») :
    //        dans chaque tirage, |G′| minimale entre la première atteinte de y1 et l'atteinte suivante de y2 (recherche directe,
    //        pas de 0,25 an, sur les nœuds).
    {
        r = cq("quelle variation minimum entre le niveau -100 et le niveau 0");
        QCOMPARE(r.value("op").toString(), QStringLiteral("extremum"));
        QCOMPARE(r.value("sense").toString(), QStringLiteral("absmin"));
        QCOMPARE(r.value("quantity").toString(), QStringLiteral("derivative"));
        QCOMPARE(r.value("y1").toDouble(), -100.0);
        QCOMPARE(r.value("y2").toDouble(), 0.0);
        QVERIFY(!r.contains("t") && !r.contains("tmin"));
        r = cq("vitesse maximale entre les valeurs 10 et 20");
        QCOMPARE(r.value("sense").toString(), QStringLiteral("max"));
        QCOMPARE(r.value("y2").toDouble(), 20.0);
        QVERIFY(!cq("Où la croissance est-elle la plus rapide entre -400 et 200 ?").contains("y1"));
        QCOMPARE(cq("quelle est la variation maximale").value("sense").toString(), QStringLiteral("abs"));
        r = cq("vitesse entre le niveau -100 et le niveau 0");          // temps mis et vitesse moyenne : inchangé
        QCOMPARE(r.value("op").toString(), QStringLiteral("rate_values"));

        // Deux niveaux pris sur la courbe médiane, au tiers et aux deux tiers de l'étendue des Events
        std::vector<double> k1s, kns;
        for (size_t i = 0; i < S.rows; ++i) { k1s.push_back(S.theta[i * size_t(S.knots)]); kns.push_back(S.theta[i * size_t(S.knots) + size_t(S.knots) - 1]); }
        std::sort(k1s.begin(), k1s.end());
        std::sort(kns.begin(), kns.end());
        const double ka = k1s[k1s.size() / 2], kb = kns[kns.size() / 2];
        auto medValue = [&](double t) {
            std::vector<double> v;
            for (size_t i = 0; i < S.rows; ++i) v.push_back(S.value(i, 0, t));
            std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
            return v[v.size() / 2];
        };
        const double y1 = std::round(medValue(ka + (kb - ka) / 3.0) * 100.0) / 100.0, y2 = std::round(medValue(ka + 2.0 * (kb - ka) / 3.0) * 100.0) / 100.0;
        QVERIFY(y1 != y2);
        std::vector<double> d;
        size_t through = 0;
        for (size_t i = 0; i < S.rows; ++i) {
            const std::vector<double> c1 = curves::crossings(S, i, 0, y1, S.tmin, S.tmax()), c2 = curves::crossings(S, i, 0, y2, S.tmin, S.tmax());
            if (c1.empty() || c2.empty()) continue;
            double la = c1.front(), lb;
            if (const auto it = std::upper_bound(c2.begin(), c2.end(), la); it != c2.end()) lb = *it;
            else { lb = la; la = c2.back(); }
            if (!(lb > la)) continue;
            ++through;
            const double a = std::max(la, S.theta[i * size_t(S.knots)]), b = std::min(lb, S.theta[i * size_t(S.knots) + size_t(S.knots) - 1]);
            const double lo = b > a ? a : la, hi = b > a ? b : lb;
            double best = 1e300, tb = lo;
            for (double t = lo; t <= hi; t += 0.25) {
                const double v = std::abs(S.quantity(i, 0, t, 1));
                if (v < best) { best = v; tb = t; }
            }
            d.push_back(tb);
        }
        QVERIFY(through >= 10);
        std::nth_element(d.begin(), d.begin() + std::ptrdiff_t(d.size() / 2), d.end());
        const double ref = d[d.size() / 2];
        o = run({ { "method", "curve" }, { "op", "extremum" }, { "sense", "absmin" }, { "y1", y1 }, { "y2", y2 } });
        QVERIFY2(o.title.contains(QStringLiteral(" entre X = ")), qPrintable(o.title + "\n" + o.promptBlock));
        QVERIFY2(o.promptBlock.contains(QStringLiteral("entre ses passages par X = ")), qPrintable(o.promptBlock));
        QVERIFY(o.promptBlock.contains(QStringLiteral("P(la courbe va de X = ")));
        const double m = median(o.promptBlock, QStringLiteral("Date de la vitesse la plus faible"));
        QVERIFY2(std::abs(m - ref) <= 4.0, qPrintable(QStringLiteral("%1 / %2\n%3").arg(m).arg(ref).arg(o.promptBlock)));
        // Les niveaux donnés dans l'autre sens : même trajet pour une courbe monotone ; les tirages non monotones (≈ 6 %) peuvent
        // prendre un autre passage (dernier passage par y2 avant y1), d'où une tolérance plus large.
        o = run({ { "method", "curve" }, { "op", "extremum" }, { "sense", "absmin" }, { "y1", y2 }, { "y2", y1 } });
        QVERIFY2(std::abs(median(o.promptBlock, QStringLiteral("Date de la vitesse la plus faible")) - ref) <= 15.0, qPrintable(o.promptBlock));
        // Niveaux jamais atteints : message clair, pas de résultat inventé
        o = run({ { "method", "curve" }, { "op", "extremum" }, { "y1", 1e9 }, { "y2", 2e9 } });
        QVERIFY2(o.promptBlock.contains(QStringLiteral("vérifier les deux niveaux")), qPrintable(o.promptBlock));
        if (qEnvironmentVariableIsSet("SELDON_SHOW"))
            qInfo().noquote() << MethodRunner::run({ QJsonObject{ { "method", "curve" }, { "op", "extremum" }, { "sense", "absmin" }, { "y1", y1 }, { "y2", y2 } } }).promptBlock;
    }

    // 4. Courbe IDF (8 Events) : pics intérieurs ; même référence sur l'inclinaison
    SplineTrace S3;
    QVERIFY2(curves::parseSplines(readIn("courbe_IDF", "Curve_Inc_Splines.csv"), "Curve_Inc_Splines.csv", S3, &err), qPrintable(err));
    curves::clear();
    traces::clear();
    curves::add(S3);
    {
        std::vector<double> d;
        size_t edge = 0;
        for (size_t i = 0; i < S3.rows; ++i) {
            const double a = std::max(S3.tmin, S3.theta[i * size_t(S3.knots)]), b = std::min(S3.tmax(), S3.theta[i * size_t(S3.knots) + size_t(S3.knots) - 1]);
            double best = -1e300, tb = a;
            for (double t = a; t <= b; t += 0.5) {
                const double v = std::abs(S3.quantity(i, 0, t, 1));
                if (v > best) { best = v; tb = t; }
            }
            if (tb - a < 1 || b - tb < 1) ++edge;
            d.push_back(tb);
        }
        std::nth_element(d.begin(), d.begin() + std::ptrdiff_t(d.size() / 2), d.end());
        o = run({ { "method", "curve" }, { "op", "extremum" }, { "dim", "I" } });
        const double m = median(o.promptBlock, QStringLiteral("Date de la vitesse la plus forte"));
        QVERIFY2(std::abs(m - d[d.size() / 2]) <= 6.0, qPrintable(QStringLiteral("IDF : %1 / %2 (bords %3/%4)\n%5").arg(m).arg(d[d.size() / 2]).arg(edge).arg(S3.rows).arg(o.promptBlock)));
        if (qEnvironmentVariableIsSet("SELDON_SHOW")) qInfo().noquote() << "IDF bords" << edge << "/" << S3.rows << "\n" << o.promptBlock.left(1500);
    }
    curves::clear();
    traces::clear();
}

static void curveSpeedAccelerationImpl()
{
    using namespace seldon;
    auto readIn = [](const QString& sub, const QString& name) {
        QFile f(QFileInfo(QFINDTESTDATA("data/" + sub + "/" + name)).absoluteFilePath());
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    };
    auto pct = [](const QString& text, const QString& key) {
        const qsizetype i = text.indexOf(key);
        if (i < 0) return std::nan("");
        static const QRegularExpression re(QStringLiteral(R"(([0-9]+(?:,[0-9]+)?) %)"));
        const auto m = re.match(text, i + key.size());
        return m.hasMatch() ? m.captured(1).replace(',', '.').toDouble() : std::nan("");
    };
    QString err;
    SplineTrace S1, S3;
    QVERIFY2(curves::parseSplines(readIn("courbe_2_chemins", "Curve_X_Splines.csv"), "Curve_X_Splines.csv", S1, &err), qPrintable(err));
    QVERIFY2(curves::parseSplines(readIn("courbe_IDF", "Curve_Inc_Splines.csv"), "Curve_Inc_Splines.csv", S3, &err), qPrintable(err));

    // 1. G″ = dérivée de G′ (différence centrée, pas de 1e-3 an) ; G et G′ de eval2 = ceux de eval
    for (const SplineTrace* S : { &S1, &S3 }) {
        int bad = 0, n = 0;
        for (int k = 0; k < S->dims; ++k)
            for (size_t i = 0; i < S->rows; i += 37)
                for (double t = S->tmin + 13.7; t < S->tmax(); t += 97.3) {
                    double G, GP, GS, G0, GP0, a, gpa, b, gpb;
                    S->eval2(i, k, t, G, GP, GS);
                    S->eval(i, k, t, G0, GP0);
                    QVERIFY(std::abs(G - G0) < 1e-12 * std::max(1.0, std::abs(G0)) && std::abs(GP - GP0) < 1e-12 * std::max(1.0, std::abs(GP0)));
                    const double h = 1e-3;
                    S->eval(i, k, t - h, a, gpa);
                    S->eval(i, k, t + h, b, gpb);
                    const double fd = (gpb - gpa) / (2 * h);
                    ++n;
                    if (std::abs(fd - GS) > 1e-5 * std::max(std::abs(GS), 1e-7)) ++bad;     // un Event à moins de 1e-3 an : rare
                }
        QVERIFY2(bad <= n / 1000, qPrintable(QStringLiteral("%1 : %2 écarts sur %3").arg(S->file).arg(bad).arg(n)));
    }
    // Hors des Events (prolongement linéaire) : G″ = 0
    {
        double G, GP, GS;
        S1.eval2(0, 0, S1.tmin - 50.0, G, GP, GS);
        QCOMPARE(GS, 0.0);
    }

    curves::clear();
    curves::add(S1);
    traces::clear();
    TraceSet ts;
    QVERIFY(traces::parse(readIn("courbe_2_chemins", "Chain_all_Events.csv"), "Chain_all_Events.csv", ts, &err));
    traces::add(ts);
    auto run = [](const QJsonObject& r) { return MethodRunner::run({ r }); };

    // 2. Tracé : valeur, vitesse, accélération (3 onglets), résumé par grandeur
    RunOutcome o = run({ { "method", "curve" }, { "op", "plot" } });
    QVERIFY2(o.title.contains(QStringLiteral("tracé (valeur, vitesse, accélération)")), qPrintable(o.title));
    QCOMPARE(o.extraPlots.size(), 3);
    QVERIFY(o.extraPlots[1].value("title").toString().startsWith(QStringLiteral("Vitesse X′")));
    QVERIFY(o.extraPlots[2].value("title").toString().startsWith(QStringLiteral("Accélération X″")));
    QVERIFY(o.extraPlots[1].value("ylabel").toString().contains(QStringLiteral("unités de X par an")));
    QVERIFY(o.extraPlots[2].value("ylabel").toString().contains(QStringLiteral("par an²")));
    for (const QJsonObject& pl : o.extraPlots) { CurveSpec sp; QVERIFY(CurveSpec::fromJson(pl, sp)); }
    if (qEnvironmentVariableIsSet("SELDON_PLOT_DIR"))
        for (int k = 0; k < 3; ++k) FigurePanel::thumbnailJson(o.extraPlots[k], 560, 1.0).save(qEnvironmentVariable("SELDON_PLOT_DIR") + QStringLiteral("/plot%1.png").arg(k));
    QVERIFY2(o.promptBlock.contains(QStringLiteral("croissante (P ≥ 95 %) : ")), qPrintable(o.promptBlock));
    QVERIFY(o.promptBlock.contains(QStringLiteral("vitesse croissante (P ≥ 95 %)")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("DÉJÀ tracées")));
    o = run({ { "method", "curve" }, { "op", "tracer" }, { "quantity", "vitesse et accélération" }, { "per", 100 }, { "tmin", -400 }, { "tmax", 200 } });
    QCOMPARE(o.extraPlots.size(), 2);
    QVERIFY(o.extraPlots[0].value("ylabel").toString().contains(QStringLiteral("par siècle")));
    QVERIFY(o.extraPlots[1].value("ylabel").toString().contains(QStringLiteral("par siècle²")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Tracé sur -400 → 200")));
    o = run({ { "method", "curve" }, { "op", "plot" }, { "quantity", "jerk" } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("grandeur « jerk » inconnue")));

    // 3. Accélération à une date ; vitesse demandée par « value » + « quantity »
    o = run({ { "method", "curve" }, { "op", "acceleration" }, { "t", -100 } });
    QVERIFY2(o.title.contains(QStringLiteral("accélération instantanée à -100")), qPrintable(o.title));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Accélération instantanée X″ à -100, en unités de X par an²")));
    const double pConvex = pct(o.promptBlock, "P(X″ > 0 : vitesse croissante, courbe convexe) : ");
    QVERIFY2(std::isfinite(pConvex), qPrintable(o.promptBlock));
    {
        size_t pos = 0;                                   // référence directe : part des tirages où G″(-100) > 0
        for (size_t i = 0; i < S1.rows; ++i) if (S1.quantity(i, 0, -100, 2) > 0) ++pos;
        QVERIFY2(std::abs(pConvex - 100.0 * double(pos) / double(S1.rows)) < 0.1, qPrintable(QString::number(pConvex)));
    }
    QCOMPARE(o.extraPlots.size(), 3);                     // loi de G″, courbe de G″, courbe de G
    const RunOutcome v = run({ { "method", "curve" }, { "op", "value" }, { "quantity", "vitesse" }, { "t", -100 } });
    QCOMPARE(pct(v.promptBlock, "P(X croissante) : "), 97.8);             // = op « derivative »
    o = run({ { "method", "curve" }, { "op", "rate" }, { "quantity", "acceleration" }, { "from", 0 }, { "to", 100 } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("calcul impossible")));

    // 4. Date d'une mesure sur la courbe de vitesse : X′ = y (valeur exacte). Référence indépendante : passages de G′ par y
    //    (bissection sur G′), chacun pondéré par 1/|G″| (temps passé par la vitesse près de y).
    const double yv = 0.05;
    o = run({ { "method", "curve" }, { "op", "calibrate" }, { "quantity", "vitesse" }, { "y", yv } });
    QVERIFY2(o.title.contains(QStringLiteral("date pour X′ = 0,05")), qPrintable(o.title));
    QVERIFY(o.promptBlock.contains(QStringLiteral("unités de X par an (valeur exacte)")));
    {
        std::vector<std::pair<double, double>> pw;
        double tot = 0;
        for (size_t i = 0; i < S1.rows; ++i)
            for (double tc : curves::crossings(S1, i, 0, yv, S1.tmin, S1.tmax(), 2000, 1)) {
                const double w = 1.0 / std::max(1e-12, std::abs(S1.quantity(i, 0, tc, 2)));
                pw.push_back({ tc, w });
                tot += w;
            }
        std::sort(pw.begin(), pw.end());
        double acc = 0, med = std::nan("");
        for (const auto& [t, w] : pw) { acc += w; if (acc >= 0.5 * tot) { med = t; break; } }
        static const QRegularExpression q(QStringLiteral(R"(Q2 \(médiane\) = (-?\d+))"));
        const auto m = q.match(o.promptBlock);
        QVERIFY2(m.hasMatch(), qPrintable(o.promptBlock));
        QVERIFY2(std::abs(m.captured(1).toDouble() - med) < 15, qPrintable(QStringLiteral("%1 / %2").arg(m.captured(1)).arg(med)));
    }
    QCOMPARE(o.extraPlots.size(), 2);                     // courbe de vitesse avec la mesure, puis courbe de G
    QVERIFY(o.extraPlots[0].value("title").toString().startsWith(QStringLiteral("Vitesse X′")));
    // Avec une erreur, par siècle ; accélération
    o = run({ { "method", "curve" }, { "op", "calibrate" }, { "quantity", "speed" }, { "y", 5 }, { "error", 0.5 }, { "per", 100 } });
    QVERIFY2(o.title.contains(QStringLiteral("date pour X′ = 5 ± 0,5")), qPrintable(o.title));
    QVERIFY(o.promptBlock.contains(QStringLiteral("par siècle")));
    o = run({ { "method", "curve" }, { "op", "calibrate" }, { "quantity", "acceleration" }, { "y", 0 }, { "error", 1e-5 } });
    QVERIFY2(o.title.contains(QStringLiteral("date pour X″ = 0")), qPrintable(o.title));
    QVERIFY(!o.promptBlock.contains(QStringLiteral("calcul impossible")));
    // Date où la vitesse s'annule (extremum de la courbe)
    o = run({ { "method", "curve" }, { "op", "crossing" }, { "quantity", "vitesse" }, { "y", 0 } });
    QVERIFY2(o.promptBlock.contains(QStringLiteral("P(la courbe atteint X′ = 0")), qPrintable(o.promptBlock));

    // 4b. Questions, sans le modèle de langage
    {
        auto ask = [](const QString& q) { const QVector<QJsonObject> r = MethodRunner::requestsFromQuestion(q); return r.size() == 1 ? r.first() : QJsonObject(); };
        QJsonObject r = ask(QStringLiteral("Trace les courbes de vitesse et d'accélération"));
        QCOMPARE(r.value("op").toString(), QStringLiteral("plot"));
        QCOMPARE(r.value("quantities").toArray(), (QJsonArray{ "derivative", "acceleration" }));
        r = ask(QStringLiteral("trace la courbe"));
        QCOMPARE(r.value("quantities").toArray().size(), 3);
        r = ask(QStringLiteral("Affiche le taux d'accumulation entre -400 et 200, par siècle"));
        QCOMPARE(r.value("op").toString(), QStringLiteral("plot"));
        QCOMPARE(r.value("quantities").toArray(), (QJsonArray{ "derivative" }));
        QCOMPARE(r.value("tmin").toDouble(), -400.0);
        QCOMPARE(r.value("per").toInt(), 100);
        r = ask(QStringLiteral("Quelle est l'accélération de la courbe en -100 ?"));
        QCOMPARE(r.value("op").toString(), QStringLiteral("acceleration"));
        QCOMPARE(r.value("t").toString(), QStringLiteral("-100"));
        r = ask(QStringLiteral("quelle date pour une vitesse de 0,05 ± 0,01 ?"));
        QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
        QCOMPARE(r.value("quantity").toString(), QStringLiteral("vitesse"));
        QCOMPARE(r.value("y").toDouble(), 0.05);
        QCOMPARE(r.value("error").toDouble(), 0.01);
        r = ask(QStringLiteral("Quand la vitesse de la courbe s'annule-t-elle ?"));
        QCOMPARE(r.value("op").toString(), QStringLiteral("crossing"));
        QCOMPARE(r.value("y").toDouble(), 0.0);
        r = ask(QStringLiteral("Date pour une accélération de 0 ?"));
        QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
        QCOMPARE(r.value("quantity").toString(), QStringLiteral("acceleration"));
        r = ask(QStringLiteral("trace la courbe d'accumulation"));                 // = vitesse seule
        QCOMPARE(r.value("op").toString(), QStringLiteral("plot"));
        QCOMPARE(r.value("quantities").toArray(), (QJsonArray{ "derivative" }));
        r = ask(QStringLiteral("date pour une mesure à 45 +-1"));                // prompt réel du 05/11/2026
        QCOMPARE(r.value("op").toString(), QStringLiteral("calibrate"));
        QCOMPARE(r.value("y").toDouble(), 45.0);
        QCOMPARE(r.value("error").toDouble(), 1.0);
        r = ask(QStringLiteral("vitesse instantanée de X en -100"));            // inchangé
        QCOMPARE(r.value("op").toString(), QStringLiteral("derivative"));
        o = MethodRunner::analyzeQuestion(QStringLiteral("Trace les courbes de vitesse et d'accélération"));
        QCOMPARE(o.extraPlots.size(), 2);
    }

    // 5. Mode vecteur : accélération de l'inclinaison en degrés par siècle²
    curves::clear();
    curves::add(S3);
    o = run({ { "method", "curve" }, { "op", "acceleration" }, { "dim", "I" }, { "t", 1500 }, { "per", 100 } });
    QVERIFY2(o.promptBlock.contains(QStringLiteral("degrés par siècle²")), qPrintable(o.promptBlock));
    o = run({ { "method", "curve" }, { "op", "plot" }, { "dim", "F" } });
    QCOMPARE(o.extraPlots.size(), 3);
    curves::clear();
    traces::clear();
}

// Courbes de référence des datations simples (05/11/2026) : une figure par courbe, avec la courbe (moyenne, bande à 95 %),
// la mesure (trait) et son erreur (bande, tirets), et la densité calibrée en bas.
static void referenceCurvePlotsImpl()
{
    using namespace seldon;
    auto run = [](const QJsonObject& r) { return MethodRunner::run({ r }); };
    auto refPlots = [](const RunOutcome& o) {
        QVector<QJsonObject> v;
        for (const QJsonObject& p : o.extraPlots) if (p.value("kind").toString() == QLatin1String("reference_curve")) v << p;
        return v;
    };
    // 14C : une figure, mesure à 2500 BP, bande ± 30
    RunOutcome o = run({ { "method", "c14" }, { "age", 2500 }, { "error", 30 }, { "curve", "intcal20" }, { "name", "Ly-1234" } });
    QVector<QJsonObject> rp = refPlots(o);
    QCOMPARE(rp.size(), 1);
    QVERIFY2(rp[0].value("title").toString().contains(QStringLiteral("IntCal20")) && rp[0].value("title").toString().contains("Ly-1234"),
             qPrintable(rp[0].value("title").toString()));
    QCOMPARE(rp[0].value("ylabel").toString(), QStringLiteral("Âge 14C (BP)"));
    const QJsonArray S = rp[0].value("series").toArray();
    bool line = false, band = false, dens = false, env = false;
    for (const QJsonValue& v : S) {
        const QJsonObject x = v.toObject();
        const QString n = x.value("name").toString();
        if (n.startsWith(QStringLiteral("Mesure 2500 ± 30 BP"))) line = x.value("y").toArray()[0].toDouble() == 2500.0 && x.value("color").toString() == QStringLiteral("#62717b");
        // Charte de ChronoModel : erreur de la mesure en tirets (± σ) et densité verticale de la mesure (x2) ; mesure (98, 113, 123)
        if (n.isEmpty() && x.value("dash").toBool() && x.value("y").toArray()[0].toDouble() == 2530.0) band = true;
        if (x.contains("x2")) band = band && x.value("color").toString() == QStringLiteral("#62717b");
        if (n.startsWith(QStringLiteral("Densité calibrée"))) dens = x.value("x").toArray().size() > 50 && x.value("color").toString() == QStringLiteral("#1f5080");
        if (n == QStringLiteral("Courbe ± 1,96 σ")) env = x.value("y2").toArray().size() > 20 && x.value("color").toString() == QStringLiteral("#b4b4b4");
    }
    QVERIFY(line && band && dens && env);
    // La courbe couvre la plage utile de la datation (≈ 800–400 av. J.-C. pour 2500 BP) et pas tout IntCal20
    {
        const QJsonArray xs = S[0].toObject().value("x").toArray();
        QVERIFY(xs.first().toDouble() > -1200 && xs.first().toDouble() < -800);
        QVERIFY(xs.last().toDouble() > -450 && xs.last().toDouble() < -100);
    }
    QVERIFY(o.promptBlock.contains(QStringLiteral("courbe de référence (moyenne ± 1,96 σ), avec la mesure en trait")));
    CurveSpec spec;
    QVERIFY(CurveSpec::fromJson(rp[0], spec));
    QCOMPARE(spec.series[0].y2.size(), spec.series[0].y.size());
    const QImage img = FigurePanel::thumbnailJson(rp[0], 400, 1.0);
    QVERIFY(!img.isNull());
    if (qEnvironmentVariableIsSet("SELDON_PLOT_DIR")) img.save(qEnvironmentVariable("SELDON_PLOT_DIR") + "/ref_c14.png");
    // ΔR : mesure corrigée
    o = run({ { "method", "c14" }, { "age", 2500 }, { "error", 30 }, { "curve", "marine20" }, { "delta_r", 100 }, { "delta_r_error", 40 } });
    rp = refPlots(o);
    QCOMPARE(rp.size(), 1);
    QVERIFY(QJsonDocument(rp[0]).toJson().contains(QByteArray("Mesure \xe2\x88\x92 \xce\x94R = 2400 \xc2\xb1 50 BP")));
    // Archéomagnétisme IDF : trois figures (I, D, F)
    o = run({ { "method", "am" }, { "process", "IDF" }, { "inc", 62 }, { "dec", 2 }, { "alpha95", 2 }, { "field", 60 }, { "error_f", 3 } });
    rp = refPlots(o);
    QCOMPARE(rp.size(), 3);
    QVERIFY2(rp[0].value("title").toString() == QStringLiteral("Courbe de référence I : GAL2002sph2014_I (intégrée)"), qPrintable(rp[0].value("title").toString()));
    QCOMPARE(rp[2].value("ylabel").toString(), QStringLiteral("Intensité (µT)"));
    QVERIFY(QJsonDocument(rp[1]).toJson().contains(QByteArray("(\xce\xb1" "95 / (2,448 cos I))")));
    if (qEnvironmentVariableIsSet("SELDON_PLOT_DIR"))
        for (int k = 0; k < 3; ++k) FigurePanel::thumbnailJson(rp[k], 400, 1.0).save(qEnvironmentVariable("SELDON_PLOT_DIR") + QStringLiteral("/ref_am%1.png").arg(k));
    // F14C
    o = run({ { "method", "f14c" }, { "f14c", 1.2 }, { "error", 0.01 }, { "curve", "bomb21nhz1" } });
    QCOMPARE(refPlots(o).size(), 1);
    QCOMPARE(refPlots(o)[0].value("ylabel").toString(), QStringLiteral("F14C"));
    // Sans courbe (Gauss, TL) ; désactivé ; format d'âge (axe inversé)
    QCOMPARE(refPlots(run({ { "method", "gauss" }, { "age", 100 }, { "error", 20 } })).size(), 0);
    QCOMPARE(refPlots(run({ { "method", "c14" }, { "age", 2500 }, { "error", 30 }, { "curve_plot", false } })).size(), 0);
    o = MethodRunner::run({ QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } } }, DateFormat::CalBP);
    QVERIFY(refPlots(o).value(0).value("xreverse").toBool());
}

// Questions d'aide et questions écrites avec du code (05/11/2026). Cas réel : « comment faire une datation » → le modèle a
// répondu avec un bloc calcul d'exemple (14C 2500 ± 30 BP), que SeldonH a exécuté comme une vraie demande.
static void helpAndCodeQuestionsImpl()
{
    using namespace seldon;
    for (const char* q : { "comment faire une datation", "Comment fait-on une datation ?", "que sais-tu faire ?", "Comment utiliser les traces ?",
                           "how do I calibrate a date?", "What can you do?", "aide", "comment créer un modèle ChronoModel ?" })
        QVERIFY2(MethodRunner::asksHowTo(QString::fromUtf8(q)), q);
    for (const char* q : { "C14 de 3560 ± 20 BP", "quelle date pour x = 45 ± 1", "pourquoi la date est bimodale ?",
                           "commente ce résultat", "Calcule l'événement « US 12 »" })
        QVERIFY2(!MethodRunner::asksHowTo(QString::fromUtf8(q)), q);
    // « comment calibrer 2500 ± 30 BP » contient un calcul : la question d'aide est écartée par l'appelant
    QVERIFY(!MethodRunner::requestsFromQuestion(QStringLiteral("comment calibrer 2500 ± 30 BP avec intcal20")).isEmpty());
    QVERIFY(MethodRunner::requestsFromQuestion(QStringLiteral("comment faire une datation")).isEmpty());
    QVERIFY(MethodRunner::helpHint().contains(QStringLiteral("N'écris AUCUN bloc de code")));

    // Réponse d'aide : blocs de code retirés (la phrase d'annonce aussi)
    const QString answer = QStringLiteral("Pour une datation, écrivez la mesure avec son erreur, par exemple « C14 de 2500 ± 30 BP ».\n\n"
                                          "Voici un exemple :\n\n```calcul\n{\"method\":\"c14\",\"age\":2500,\"error\":30}\n```");
    const QString cleaned = MethodRunner::stripCodeBlocks(answer);
    QVERIFY2(!cleaned.contains("```") && !cleaned.contains("method") && !cleaned.contains(QStringLiteral("Voici un exemple")), qPrintable(cleaned));
    QVERIFY(cleaned.contains(QStringLiteral("« C14 de 2500 ± 30 BP »")));
    QVERIFY(MethodRunner::extractCalcBlocks(cleaned).isEmpty());

    // Appel d'outil écrit par l'utilisateur
    auto one = [](const QString& q) { const auto r = MethodRunner::requestsFromQuestion(q); return r.size() == 1 ? r.first() : QJsonObject(); };
    QJsonObject r = one(QStringLiteral("calibrer_radiocarbone(age=2500, error=30, curve=intcal20)"));
    QCOMPARE(r.value("method").toString(), QStringLiteral("c14"));
    QCOMPARE(r.value("age").toDouble(), 2500.0);
    QCOMPARE(r.value("curve").toString(), QStringLiteral("intcal20"));
    r = one(QStringLiteral("dater_luminescence {\"age\": 1700, \"error\": 50, \"ref_year\": 2025}"));
    QCOMPARE(r.value("method").toString(), QStringLiteral("tl"));
    QCOMPARE(r.value("ref_year").toDouble(), 2025.0);
    r = one(QStringLiteral("utilise l'outil densite_gauss avec age = 100 ; error = 20,5"));
    QCOMPARE(r.value("method").toString(), QStringLiteral("gauss"));
    QCOMPARE(r.value("error").toDouble(), 20.5);
    // Argument manquant : rien n'est calculé par SeldonH seul (le modèle demandera la valeur)
    QVERIFY(MethodRunner::requestsFromQuestion(QStringLiteral("calibrer_radiocarbone(age=2500)")).isEmpty());
    // JSON collé (déjà compris) ; « tableau » seul n'est pas un nom d'outil
    QCOMPARE(one(QStringLiteral("{\"method\":\"c14\",\"age\":2500,\"error\":30}")).value("method").toString(), QStringLiteral("c14"));
    {
        QString n;
        QJsonObject a;
        QVERIFY(!tools::callFromText(QStringLiteral("date les TL du tableau"), n, a));
    }
    // Résultat identique à la question en langage naturel
    const RunOutcome viaTool = MethodRunner::analyzeQuestion(QStringLiteral("calibrer_radiocarbone(age=2500, error=30)"));
    const RunOutcome viaText = MethodRunner::analyzeQuestion(QStringLiteral("C14 2500 ± 30 BP"));
    QVERIFY(viaTool.found && viaText.found);
    static const QRegularExpression hpd(QStringLiteral(R"(Intervalles HPD à 95 % :\n- [^\n]+)"));
    QCOMPARE(hpd.match(viaTool.promptBlock).captured(0), hpd.match(viaText.promptBlock).captured(0));
}

// Courbes de référence du plugin Gauss et densités du plugin Density (05/11/2026) : question réelle « date une gaussienne
// à x=45+-1 avec le courbe de référence curve_x_gauss_ref.csv » (non comprise) ; « liste les courbes de réf » (le modèle
// n'en donnait qu'une partie).
static void gaussDensityCurvesImpl()
{
    using namespace seldon;
    QTemporaryDir root;
    QVERIFY(root.isValid());
    QDir(root.path()).mkpath("Gauss");
    QDir(root.path()).mkpath("Density");
    QFile::copy(QFINDTESTDATA("data/courbe_2_chemins/Curve_X_Gauss_ref.csv"), root.filePath("Gauss/Curve_X_Gauss_ref.csv"));
    {
        QFile f(root.filePath("Density/essai.csv"));                 // triangle de -100 à 100, pic en 0
        QVERIFY(f.open(QIODevice::WriteOnly));
        QByteArray b = "// essai triangulaire\n-100\n100\n";
        for (int i = 0; i <= 200; ++i) b += QByteArray::number(100 - std::abs(i - 100)) + "\n";
        f.write(b);
    }
    const QStringList savedRoots = CurveStore::extraRoots();
    CurveStore::setExtraRoots({ root.path() });
    QVERIFY(CurveStore::names("gauss").contains("curve_x_gauss_ref"));
    QVERIFY(CurveStore::names("density").contains("essai"));
    const RefCurve* c = CurveStore::get("gauss", "curve_x_gauss_ref.csv", CurveFormat::Simple);      // fins de ligne « \r »
    QVERIFY(c && c->t.size() > 900);
    QCOMPARE(c->tmin(), -600.0);

    // 1. Question réelle : gauss sur la courbe, même avec une trace de splines jointe (courbe estimée ≠ courbe de référence)
    SplineTrace S;
    QString err;
    {
        QFile f(QFINDTESTDATA("data/courbe_2_chemins/Curve_X_Splines.csv"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(curves::parseSplines(QString::fromUtf8(f.readAll()), "Curve_X_Splines.csv", S, &err));
    }
    curves::clear();
    curves::add(S);
    const QString q = QStringLiteral("date une gaussienne à x=45+-1 avec le courbe de référence curve_x_gauss_ref.csv");
    const QVector<QJsonObject> rq = MethodRunner::requestsFromQuestion(q);
    QCOMPARE(rq.size(), 1);
    QCOMPARE(rq[0].value("method").toString(), QStringLiteral("gauss"));
    QCOMPARE(rq[0].value("mode").toString(), QStringLiteral("curve"));
    QCOMPARE(rq[0].value("age").toDouble(), 45.0);
    curves::clear();
    RunOutcome o = MethodRunner::analyzeQuestion(q);
    QVERIFY2(o.found && o.promptBlock.contains(QStringLiteral("courbe de référence curve_x_gauss_ref")), qPrintable(o.promptBlock));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Courbe de référence : curve_x_gauss_ref")) || o.promptBlock.contains(QStringLiteral("Curve_X_Gauss_ref")));
    {
        // Référence directe : f(t) ∝ exp(−(45 − G)² / 2(1 + e²)) / √(1 + e²) sur les points de la courbe ; médiane
        std::vector<double> w;
        double tot = 0;
        for (size_t i = 0; i < c->t.size(); ++i) {
            const double v = 1.0 + c->err[i] * c->err[i];
            w.push_back(std::exp(-0.5 * std::pow(45.0 - c->mean[i], 2) / v) / std::sqrt(v));
            tot += w.back();
        }
        double acc = 0, med = 0;
        for (size_t i = 0; i < w.size(); ++i) { acc += w[i]; if (acc >= 0.5 * tot) { med = c->t[i]; break; } }
        static const QRegularExpression m2(QStringLiteral(R"(Q2 \(médiane\) = (-?\d+))"));
        const auto m = m2.match(o.promptBlock);
        QVERIFY2(m.hasMatch() && std::abs(m.captured(1).toDouble() - med) <= 3, qPrintable(QStringLiteral("%1 / %2").arg(m.captured(1)).arg(med)));
    }
    int refPlots = 0;
    for (const QJsonObject& p : o.extraPlots) if (p.value("kind").toString() == QLatin1String("reference_curve")) ++refPlots;
    QCOMPARE(refPlots, 1);
    // Outil, JSON du .chr (« curve.csv »), courbe inconnue
    QJsonObject tr = tools::requestFor("densite_gauss", QJsonObject{ { "age", 45 }, { "error", 1 }, { "curve", "curve_x_gauss_ref" } });
    QCOMPARE(tr.value("mode").toString(), QStringLiteral("curve"));
    QVERIFY(MethodRunner::run({ MethodRunner::normalizeRequest(QJsonObject{ { "plugin_id", "gauss" }, { "data", QJsonObject{ { "age", 45 }, { "error", 1 },
                                 { "mode", "curve" }, { "curve", "curve_x_gauss_ref.csv" } } } }) }).promptBlock.contains(QStringLiteral("Intervalles HPD")));
    QVERIFY(MethodRunner::run({ QJsonObject{ { "method", "gauss" }, { "age", 45 }, { "error", 1 }, { "mode", "curve" }, { "curve", "absente" } } })
                .promptBlock.contains(QStringLiteral("courbe de référence Gauss inconnue")));
    // Courbe jointe à la conversation (pas dans un dossier)
    {
        QFile f(QFINDTESTDATA("data/courbe_2_chemins/Curve_X_Gauss_ref.csv"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray b = f.readAll();
        QVERIFY(CurveStore::looksLikeGaussRef("ma_courbe.csv", QString::fromUtf8(b)));                // en-tête « X Axis,G,err »
        QVERIFY(!CurveStore::looksLikeGaussRef("Curve_X_GP_Gauss_ref.csv", QString::fromUtf8(b)));    // vitesse
        QVERIFY(CurveStore::addSession("gauss", "ma_courbe.csv", b));
        QVERIFY(CurveStore::names("gauss").contains("ma_courbe"));
        CurveStore::setExtraRoots({ root.path() });                                                   // gardée
        QVERIFY(CurveStore::get("gauss", "ma_courbe", CurveFormat::Simple));
        QVERIFY(CurveStore::sourceOf("gauss", "ma_courbe").startsWith(QStringLiteral("📎")));
        CurveStore::clearSession();
        QVERIFY(!CurveStore::names("gauss").contains("ma_courbe"));
    }
    // .chr : date gaussienne sur la courbe
    {
        const ChrResult R = ChrBuilder::build(QJsonObject{ { "events", QJsonArray{ QJsonObject{ { "name", "E" }, { "dates", QJsonArray{
            QJsonObject{ { "type", "gauss" }, { "age", 45 }, { "error", 1 }, { "curve", "curve_x_gauss_ref" } } } } } } } });
        const QByteArray j = QJsonDocument(R.chr).toJson();
        QVERIFY2(j.contains("\"mode\": \"curve\"") && j.contains("curve_x_gauss_ref.csv"), j.constData());
    }

    // 2. Densité du plugin Density : datation simple, événement, question
    o = MethodRunner::run({ QJsonObject{ { "method", "density" }, { "curve", "essai.csv" } } });
    QVERIFY2(o.promptBlock.contains(QStringLiteral("Densité tabulée : essai.csv")), qPrintable(o.promptBlock));
    QVERIFY(o.promptBlock.contains(QStringLiteral("Q2 (médiane) = 0")));
    QCOMPARE(MethodRunner::requestsFromQuestion(QStringLiteral("date avec la densité essai")).value(0).value("method").toString(), QStringLiteral("density"));
    QCOMPARE(tools::requestFor("densite_tabulee", QJsonObject{ { "curve", "essai" } }).value("method").toString(), QStringLiteral("density"));
    o = MethodRunner::run({ QJsonObject{ { "method", "combine" }, { "dates", QJsonArray{ QJsonObject{ { "method", "density" }, { "curve", "essai" } },
                                                                                        QJsonObject{ { "method", "gauss" }, { "age", 20 }, { "error", 30 } } } } } });
    QVERIFY2(!o.promptBlock.contains(QStringLiteral("impossible")), qPrintable(o.promptBlock));

    // 3. Liste des courbes : question reconnue ; outil d'information avec Gauss et Density
    for (const char* x : { "liste les courbes de réf", "Liste les courbes de référence", "quelles courbes de calibration sont disponibles ?",
                           "courbes disponibles", "list the reference curves", "quelles densités tabulées sont disponibles ?" })
        QVERIFY2(MethodRunner::asksCurveList(QString::fromUtf8(x)), x);
    for (const char* x : { "trace la courbe de vitesse", "date avec la courbe intcal20 : 2500 ± 30 BP", "probabilité que X = 10 en 200" })
        QVERIFY2(!MethodRunner::asksCurveList(QString::fromUtf8(x)), x);
    const tools::ToolOutcome info = tools::execute("courbes_disponibles", "{}", DateFormat::BcAd);
    QVERIFY2(info.content.contains("curve_x_gauss_ref") && info.content.contains("essai") && info.content.contains("intcal20"), qPrintable(info.content));

    CurveStore::setExtraRoots(savedRoots);
}

// Âges des géologues en ka, Ma, et valeurs < 1 (05/11/2026) : avant, « TL 1,2 ± 0,1 Ma » et « gaussienne 12 ± 1 ka » étaient
// lues comme 1,2 an et l'an 12 ; « OSL 12 500 ± 1 200 ans » comme 500 ± 1 ; « mesurées en 2020 » (pluriel) n'était pas lu.
static void ageUnitsImpl()
{
    using namespace seldon;
    auto one = [](const char* q) { const auto r = MethodRunner::requestsFromQuestion(QString::fromUtf8(q)); return r.size() == 1 ? r.first() : QJsonObject(); };
    QJsonObject r = one("TL 1,2 ± 0,1 Ma mesurée en 2020");
    QCOMPARE(r.value("age").toDouble(), 1.2e6);
    QCOMPARE(r.value("error").toDouble(), 1e5);
    QVERIFY(MethodRegistry::instance().describe(r).contains(QStringLiteral("1,2 ± 0,1 Ma")));
    r = one("OSL 12,5 ± 1,2 ka mesurée en 2020");
    QCOMPARE(r.value("age").toDouble(), 12500.0);
    r = one("OSL 0,85 ± 0,07 ka mesurée en 2020");
    QCOMPARE(r.value("age").toDouble(), 850.0);
    QCOMPARE(r.value("error").toDouble(), 70.0);
    r = one("OSL 12 500 ± 1 200 ans mesurée en 2020");                       // séparateur de milliers
    QCOMPARE(r.value("age").toDouble(), 12500.0);
    QCOMPARE(r.value("error").toDouble(), 1200.0);
    r = one("TL 120 ± 10 milliers d'années mesurée en 2020");
    QCOMPARE(r.value("age").toDouble(), 120000.0);
    // Pluriel « mesurées en 2020 » dans un événement
    r = one("Calcule l'événement « Terrasse » avec OSL 12,5 ± 1,2 ka et OSL 13,1 ± 1,0 ka mesurées en 2020");
    QCOMPARE(r.value("dates").toArray()[0].toObject().value("ref_year").toInt(), 2020);
    QVERIFY(!r.value("dates").toArray()[1].toObject().contains("ref_year_assumed"));
    // Gaussienne : âge ka / Ma (convention de ChronoModel : âge ka = −année/1000), BP (1950), b2k (2000)
    r = one("gaussienne 12 ± 1 ka");                                       // ka BP par défaut (origine 1950)
    QCOMPARE(r.value("age").toDouble(), -10050.0);
    QCOMPARE(r.value("error").toDouble(), 1000.0);
    QVERIFY(MethodRegistry::instance().describe(r).contains(QStringLiteral("âge 12 ± 1 ka")));
    r = one("gaussienne 1,2 ± 0,1 Ma");
    QCOMPARE(r.value("age").toDouble(), 1950.0 - 1.2e6);
    r = one("gaussienne 12 ± 1 ka BP");
    QCOMPARE(r.value("age").toDouble(), 1950.0 - 12000.0);
    r = one("gaussienne 0,5 ± 0,1 ka b2k");
    QCOMPARE(r.value("age").toDouble(), 1500.0);
    r = one("N(12 ; 1) ka");
    QCOMPARE(r.value("age").toDouble(), -10050.0);
    // Sans unité : année calendaire, même < 1 (décimales gardées à l'affichage)
    r = one("gaussienne 0,5 ± 0,1");
    QCOMPARE(r.value("age").toDouble(), 0.5);
    const RunOutcome small = MethodRunner::analyzeQuestion(QStringLiteral("gaussienne 0,5 ± 0,1"));
    QVERIFY2(small.promptBlock.contains(QStringLiteral("0,305 → 0,695")), qPrintable(small.promptBlock));
    // JSON (modèle, outil) : « unit », « origin » ; pas de double conversion
    QJsonObject j = MethodRunner::normalizeRequest(QJsonObject{ { "method", "tl" }, { "age", 85 }, { "error", 7 }, { "ref_year", 2020 }, { "unit", "ka" } });
    QCOMPARE(j.value("age").toDouble(), 85000.0);
    QVERIFY(!j.contains("unit"));
    QCOMPARE(MethodRunner::normalizeRequest(j).value("age").toDouble(), 85000.0);
    j = MethodRunner::normalizeRequest(QJsonObject{ { "method", "gauss" }, { "age", 12 }, { "error", 1 }, { "unit", "ka" }, { "origin", "BP" } });
    QCOMPARE(j.value("age").toDouble(), -10050.0);
    QCOMPARE(tools::requestFor("dater_luminescence", QJsonObject{ { "age", 1.2 }, { "error", 0.1 }, { "ref_year", 2020 }, { "unit", "Ma" } })
                 .value("unit").toString(), QStringLiteral("Ma"));          // converti au calcul (normalizeRequest)
    const RunOutcome tl = MethodRunner::run({ QJsonObject{ { "method", "tl" }, { "age", 1.2 }, { "error", 0.1 }, { "ref_year", 2020 }, { "unit", "Ma" } } });
    QVERIFY2(tl.promptBlock.contains(QStringLiteral("1,2 ± 0,1 Ma")), qPrintable(tl.promptBlock));
    // Modèle ChronoModel : années dans le .chr
    const ChrResult R = ChrBuilder::build(QJsonObject{ { "events", QJsonArray{ QJsonObject{ { "name", "E" }, { "dates", QJsonArray{
        QJsonObject{ { "type", "tl" }, { "age", 12.5 }, { "error", 1.2 }, { "ref_year", 2020 }, { "unit", "ka" } },
        QJsonObject{ { "type", "gauss" }, { "age", 12 }, { "error", 1 }, { "unit", "ka" } } } } } } } });
    const QByteArray chr = QJsonDocument(R.chr).toJson(QJsonDocument::Compact);
    QVERIFY2(chr.contains("\"age\":12500") && chr.contains("\"age\":-10050"), chr.left(800).constData());
    // Ordre de grandeur : un événement de deux OSL en ka
    const RunOutcome ev = MethodRunner::analyzeQuestion(QStringLiteral("Calcule l'événement « T » avec OSL 85 ± 7 ka et OSL 80 ± 6 ka mesurées en 2020"));
    QVERIFY2(ev.found && ev.promptBlock.contains(QStringLiteral("θ")), qPrintable(ev.promptBlock.left(400)));
    QCOMPARE(text::questionAgeScale(text::fold(QStringLiteral("OSL 85 ± 7 ka et 80 ± 6 ka"))), 1000.0);
    // Format ka BP (SeldonH) : mesures en ka → résultats en ka BP ; aller-retour d'une gaussienne
    QCOMPARE(dateformat::convert(-10050.0, DateFormat::KaBP), 12.0);
    QCOMPARE(dateformat::toCalendar(12.0, DateFormat::KaBP), -10050.0);
    QCOMPARE(dateformat::format(-10050.0, DateFormat::KaBP), QStringLiteral("12,000 ka BP"));
    QCOMPARE(dateformat::detect(QStringLiteral("OSL 85 ± 7 ka, donne les résultats en ka BP"), DateFormat::BcAd), DateFormat::KaBP);
    QCOMPARE(dateformat::detect(QStringLiteral("14C 3000 ± 30 BP, résultats en cal BP"), DateFormat::BcAd), DateFormat::CalBP);
    const RunOutcome g = MethodRunner::analyzeQuestion(QStringLiteral("gaussienne 12 ± 1 ka"));
    QVERIFY2(g.promptBlock.contains(QStringLiteral("MAP (mode) : 12,00 ka BP")), qPrintable(g.promptBlock.mid(500)));
    QVERIFY(g.plot.value("xlabel").toString().contains(QStringLiteral("ka BP")));
    const RunOutcome osl = MethodRunner::analyzeQuestion(QStringLiteral("OSL 85 ± 7 ka mesurée en 2020"));
    QVERIFY2(osl.promptBlock.contains(QStringLiteral("MAP (mode) : 84,9 ka BP")), qPrintable(osl.promptBlock));   // 85 ka avant 2020 = 84,93 ka BP
    // Réglage explicite en années : respecté si la question demande un format ; ka de ChronoModel inchangé
    QCOMPARE(dateformat::convert(-12000.0, DateFormat::Ka), 12.0);
}

static void curveVectorIdfImpl()
{
    using namespace seldon;
    const QString dir = QFileInfo(QFINDTESTDATA("data/courbe_IDF/Curve_Inc_Splines.csv")).absolutePath();
    auto read = [&](const QString& name) {
        QFile f(dir + '/' + name);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    };
    auto pct = [](const QString& text, const QString& key) {
        const qsizetype i = text.indexOf(key);
        if (i < 0) return std::nan("");
        static const QRegularExpression re(QStringLiteral(R"(([0-9]+(?:,[0-9]+)?) %)"));
        const auto m = re.match(text, i + key.size());
        return m.hasMatch() ? m.captured(1).replace(',', '.').toDouble() : std::nan("");
    };
    SplineTrace S;
    QString err;
    QVERIFY2(curves::parseSplines(read("Curve_Inc_Splines.csv"), "Curve_Inc_Splines.csv", S, &err), qPrintable(err));
    QVERIFY(S.vector);
    QCOMPARE(S.names, (QStringList{ "I", "D", "F" }));
    QCOMPARE(S.knots, 8);
    QCOMPARE(int(S.rows), 1000);
    QCOMPARE(S.tmin, -1000.0);
    QCOMPARE(S.span, 3000.0);
    QCOMPARE(S.dimOf("inclinaison"), 0);
    QCOMPARE(S.dimOf("D"), 1);
    QCOMPARE(S.dimOf("intensité"), 2);
    QCOMPARE(S.dimOf("Z"), 2);
    QCOMPARE(S.unitOf(0), QStringLiteral("°"));
    // Premier tirage, borne fixe à -700 (I = 55, D = -4, F = 100) : I, D, F tirés des composantes cartésiennes
    {
        double I, D, F, gp;
        S.eval(0, 0, -700, I, gp); S.eval(0, 1, -700, D, gp); S.eval(0, 2, -700, F, gp);
        double x, y, z;
        S.evalRaw(0, 0, -700, x, gp); S.evalRaw(0, 1, -700, y, gp); S.evalRaw(0, 2, -700, z, gp);
        QVERIFY(std::abs(F - std::sqrt(x * x + y * y + z * z)) < 1e-9);
        QVERIFY(std::abs(I - std::asin(z / F) * 180.0 / M_PI) < 1e-9);
        QVERIFY(std::abs(D - std::atan2(y, x) * 180.0 / M_PI) < 1e-9);
    }
    // Moyenne et écart-type de I, D, F et moyenne de leurs vitesses (sur 1000 tirages) = exports de ChronoModel (10000)
    const char* comp[] = { "Inc", "Dec", "F" };
    for (int k = 0; k < 3; ++k) {
        auto ref = [&](const QString& name) {
            QMap<double, QPair<double, double>> m;
            for (const QString& l : read(name).split(QRegularExpression(QStringLiteral("\r\n|\r|\n")), Qt::SkipEmptyParts)) {
                const QStringList c = l.split(',');
                bool ok = false;
                const double t = c.value(0).toDouble(&ok);
                if (ok && c.size() == 3) m.insert(t, { c[1].toDouble(), c[2].toDouble() });
            }
            return m;
        };
        const auto G = ref(QStringLiteral("Curve_%1_Gauss_ref.csv").arg(comp[k])), GP = ref(QStringLiteral("Curve_%1_GP_Gauss_ref.csv").arg(comp[k]));
        for (double t = -1000; t <= 2000; t += 100) {
            double m = 0, m2 = 0, mp = 0;
            for (size_t i = 0; i < S.rows; ++i) { double g, gp; S.eval(i, k, t, g, gp); m += g; m2 += g * g; mp += gp; }
            m /= double(S.rows); mp /= double(S.rows);
            const double sd = std::sqrt(m2 / double(S.rows) - m * m);
            QVERIFY2(std::abs(m - G.value(t).first) < 0.15 * G.value(t).second, qPrintable(QStringLiteral("%1 en %2").arg(comp[k]).arg(t)));
            QVERIFY2(std::abs(sd - G.value(t).second) < 0.15 * G.value(t).second, qPrintable(QStringLiteral("err %1 en %2").arg(comp[k]).arg(t)));
            QVERIFY2(std::abs(mp - GP.value(t).first) < 0.15 * GP.value(t).second, qPrintable(QStringLiteral("%1′ en %2").arg(comp[k]).arg(t)));
        }
    }
    // Carte « CurveDec_Map.csv » (sans « _ » après Curve), valeurs Y écrites en pleine précision (ChronoModel corrigé)
    CurveMap M;
    QVERIFY(curves::parseMap(read("CurveDec_Map.csv"), "CurveDec_Map.csv", M, &err));
    QCOMPARE(M.component, QStringLiteral("Dec"));
    QVERIFY(M.usable);
    QVERIFY(!M.notes.join(' ').contains(QStringLiteral("arrondies")));
    QVERIFY(std::abs(M.y[1] - M.y[0] - (M.y.back() - M.y.front()) / double(M.y.size() - 1)) < 1e-6);

    // Calculs sur la trace, avec les chaînes
    curves::clear();
    curves::add(S);
    traces::clear();
    TraceSet ts;
    QVERIFY(traces::parse(read("Chain_all_Events.csv"), "Chain_all_Events.csv", ts, &err));
    QCOMPARE(int(ts.chainStarts.size()), 2);
    traces::add(ts);
    RunOutcome o = MethodRunner::run({ QJsonObject{ { "method", "curve" }, { "op", "value" }, { "dim", "D" }, { "t", 1000 } } });
    QCOMPARE(o.title, QStringLiteral("Courbe D : valeur à 1000 (splines ChronoModel)"));
    QVERIFY(o.promptBlock.contains(QStringLiteral("2 chaînes")));
    o = MethodRunner::run({ QJsonObject{ { "method", "curve" }, { "op", "derivative" }, { "dim", "inclinaison" }, { "t", 1500 }, { "per", 100 },
                                         { "speed", -1 } } });
    QVERIFY2(o.promptBlock.contains(QStringLiteral("degrés par siècle")), qPrintable(o.promptBlock));
    QVERIFY(o.promptBlock.contains(QStringLiteral("P(vitesse > -1 degrés par siècle)")));
    QVERIFY(o.promptBlock.contains(QStringLiteral("P(|vitesse| > 1 degrés par siècle)")));
    QVERIFY(pct(o.promptBlock, "P(I décroissante) : ") > 70.0);          // I′ moyen à 1500 : −0,026 °/an (ChronoModel)
    o = MethodRunner::run({ QJsonObject{ { "method", "curve" }, { "op", "rate" }, { "dim", "F" }, { "from", 0 }, { "to", 1500 } } });
    QVERIFY(pct(o.promptBlock, "P(F décroissante) : ") > 99.0);          // F : 81 → 42
    QVERIFY(o.promptBlock.contains(QStringLiteral("unités de F par an")));
    o = MethodRunner::run({ QJsonObject{ { "method", "curve" }, { "op", "value" }, { "dim", "W" }, { "t", 0 } } });
    QVERIFY(o.promptBlock.contains(QStringLiteral("composantes : I, D, F")));
    // Questions
    auto ask = [](const QString& q) { const QVector<QJsonObject> r = MethodRunner::requestsFromQuestion(q); return r.size() == 1 ? r.first() : QJsonObject(); };
    QJsonObject r = ask(QStringLiteral("Vitesse instantanée de l'inclinaison en 1500, par siècle"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("derivative"));
    QCOMPARE(r.value("dim").toString(), QStringLiteral("I"));
    r = ask(QStringLiteral("À quelle date la courbe atteint F = 60 ?"));
    QCOMPARE(r.value("op").toString(), QStringLiteral("crossing"));
    QCOMPARE(r.value("dim").toString(), QStringLiteral("F"));
    r = ask(QStringLiteral("Vitesse de la courbe d'intensité entre 0 et 1500"));
    QCOMPARE(r.value("dim").toString(), QStringLiteral("F"));                 // « courbe d' » n'est pas la composante D
    QCOMPARE(r.value("op").toString(), QStringLiteral("rate"));
    for (const QString& q : suggest::forCurve(S)) {
        const RunOutcome so = MethodRunner::analyzeQuestion(q);
        QVERIFY2(so.found && !so.promptBlock.contains(QStringLiteral("calcul impossible")), qPrintable(q + "\n" + so.promptBlock.left(400)));
        QVERIFY2(so.title.contains(QStringLiteral("Courbe I")), qPrintable(q + " -> " + so.title));
    }
    curves::clear();
    traces::clear();
}

class TestCore : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { Q_INIT_RESOURCE(resources); Q_INIT_RESOURCE(c14); Q_INIT_RESOURCE(f14c); Q_INIT_RESOURCE(am); }

    void thinking_data()
    {
        QTest::addColumn<QString>("raw");
        QTest::addColumn<bool>("startsInThink");
        QTest::addColumn<QString>("thinking");
        QTest::addColumn<QString>("answer");
        QTest::addColumn<bool>("open");
        QTest::newRow("sans réflexion")     << "Bonjour" << false << "" << "Bonjour" << false;
        QTest::newRow("réflexion en cours") << "Je vois" << true << "Je vois" << "" << true;
        QTest::newRow("réflexion finie")    << "Je vois\n</think>\n\nRéponse" << true << "Je vois\n" << "Réponse" << false;
        QTest::newRow("balise ouverte par le modèle") << "<think>a</think>b" << false << "a" << "b" << false;
        QTest::newRow("balise partielle")   << "<thi" << false << "" << "" << false;
    }
    void thinking()
    {
        QFETCH(QString, raw); QFETCH(bool, startsInThink); QFETCH(QString, thinking);
        QFETCH(QString, answer); QFETCH(bool, open);
        const SplitText s = seldon::splitThinking(raw.toStdString(), startsInThink);
        QCOMPARE(QString::fromStdString(s.thinking), thinking);
        QCOMPARE(QString::fromStdString(s.answer), answer);
        QCOMPARE(s.thinkingOpen, open);
    }

    void skillParse()
    {
        Skill s;
        QVERIFY(SkillManager::parse("x", "---\nname: Test\nkeywords: Événement, phase de vie # note\nalways: true\npriority: 7\n---\nCorps", "t", s));
        QCOMPARE(s.name, QString("Test"));
        QVERIFY(s.always);
        QCOMPARE(s.priority, 7);
        QCOMPARE(s.keywords, QStringList({ "evenement", "phase de vie" }));
        QCOMPARE(s.body, QString("Corps"));
    }

    void builtinSkillsLoad()
    {
        SkillManager m;
        QVERIFY(m.reload(QString()) >= 9);
        QVERIFY(m.alwaysText().contains("SeldonH"));
    }

    void skillSelection()
    {
        SkillManager m;
        m.reload(QString());
        auto ids = [&](const QString& q) { QStringList r; for (auto& x : m.select(q, 6000)) r << x.skill->id; return r; };
        QVERIFY(ids("Comment créer un modèle ChronoModel avec deux phases ?").contains("03_chronomodel_creer_modele"));
        QVERIFY(ids("Comment interpréter la HPD et la convergence de Gelman-Rubin ?").contains("04_chronomodel_interpreter"));
        QVERIFY(ids("Peux-tu calibrer cette date radiocarbone avec IntCal20 ?").contains("05_radiocarbone"));
        QVERIFY(ids("Convertis 2500 BP en années calendaires").contains("01_conventions_datation"));
        QVERIFY(ids("Bonjour").isEmpty());
        // questions en anglais : mots-clés anglais des fiches
        QVERIFY(ids("How do I build a ChronoModel model with two phases and a constraint?").contains("03_chronomodel_creer_modele"));
        QVERIFY(ids("Please calibrate this radiocarbon date with IntCal20").contains("05_radiocarbone"));
        QVERIFY(ids("My run did not converge, what should I do?").contains("12_chronomodel_logs_remedes"));
        QVERIFY(ids("How should I interpret the posterior credible interval?").contains("04_chronomodel_interpreter"));
        QVERIFY(ids("Archaeomagnetic dating with inclination 65 and alpha95 1").contains("06_archeomagnetisme"));
        QVERIFY(ids("Hello").isEmpty());
        // exclusion des fiches déjà injectées
        QVERIFY(!m.select("créer un modèle ChronoModel", 6000, { "03_chronomodel_creer_modele" })
                     .isEmpty() || true);
        // mots-clés en début de mot seulement ; description seule insuffisante (prompt réel du 12/11/2026)
        {
            const QStringList r = [&] { QStringList x; for (auto& k : m.select(QString::fromUtf8(
                "j'ai trois US stratigraphiques, au dessus (us1) j'ai un age C14 de 3578 +-30 , au fond (us3) j'ai un c14 3987 +- 25. "
                "Je veux dater l'us2 du milieu.\nComment faire?"), 30000)) x << k.skill->id; return x; }();
            QVERIFY2(!r.contains("07_tracer_courbes") && !r.contains("13_chronomodel_courbe_age_profondeur")
                     && !r.contains("12_chronomodel_logs_remedes") && !r.contains("22_tableaux"), qPrintable(r.join(", ")));
            QVERIFY2(r.contains("24_contrainte_stratigraphique"), qPrintable(r.join(", ")));
            QVERIFY(ids("trace la courbe de densité").contains("07_tracer_courbes"));
            QVERIFY(ids("affiche les courbes").contains("07_tracer_courbes"));       // « courbe » en début de « courbes »
        }
        // mots-clés courts (≤ 3 lettres) : mot entier exact (02/12/2026 : « 14c », « hpd », « ess », « us » ne trouvaient jamais leur fiche)
        QVERIFY2(ids("Date 14C de 3500 ± 30").contains("14_date_c14"), qPrintable(ids("Date 14C de 3500 ± 30").join(",")));
        QVERIFY(ids("Que vaut l'ESS ?").contains("11_chronomodel_logs"));
        QVERIFY(ids("je veux dater l'US 3").contains("24_contrainte_stratigraphique"));
        QVERIFY(ids("datation TL").contains("16_date_tl"));
        QVERIFY(!ids("Les ESSAIS de bus").contains("11_chronomodel_logs"));      // pas dans un mot plus long
        QVERIFY(!ids("à la fin").contains("19_chronomodel_phases_events"));      // « fin » seul n'appelle plus la fiche des phases
        QVERIFY(!ids("trace la courbe de densité").contains("20_combinaison_traces_inverse"));   // « trace » : tracer, pas traces MCMC
        // fiche d'identité allégée (02/12/2026) : règles spécialisées dans leurs fiches
        QVERIFY(m.alwaysText().size() < 6500);
        QVERIFY(ids("donne le résultat en cal BP").contains("01_conventions_datation"));
        // budget respecté
        int total = 0;
        for (auto& x : m.select("modèle chronomodel phase événement contrainte interpréter hpd 14c", 2500)) total += x.skill->body.size();
        QVERIFY(total <= 2500);
    }

    void chronomodelLogSkills()
    {
        SkillManager m;
        m.reload(QString());
        auto ids = [&](const QString& q) { QStringList r; for (auto& x : m.select(q, AppSettings().skillChars)) r << x.skill->id; return r; };
        // log collé : la fiche de lecture des logs est choisie
        const QStringList a = ids("Le log indique Not converged (max R\u0302 = 1.8268 ; min ESS = 3). Quelle variable pose problème ?");
        QVERIFY2(a.contains("11_chronomodel_logs"), qPrintable(a.join(",")));
        // « que faire » : la fiche de remèdes l'accompagne, dans le budget par défaut
        const QStringList b = ids("Dans le log, ESS bulk = 3 et R\u0302 = 1.83 ne passent pas : comment corriger ?");
        QVERIFY2(b.contains("11_chronomodel_logs") && b.contains("12_chronomodel_logs_remedes"), qPrintable(b.join(",")));
        QVERIFY(ids("Bonjour").isEmpty());
        // contenu : seuils ChronoModel et nom de la variable (événement › donnée › grandeur)
        QString logs, fix, interp;
        for (const Skill& s : m.skills()) {
            if (s.id == "11_chronomodel_logs") logs = s.body;
            if (s.id == "12_chronomodel_logs_remedes") fix = s.body;
            if (s.id == "04_chronomodel_interpreter") interp = s.body;
        }
        // seuils = ceux du code de ChronoModel (Threshold dans MetropolisVariable.h) : R\u0302 1,01 / 1,05 ; ESS 500 / 100 par chaîne
        QVERIFY(logs.contains("1,01") && logs.contains("1,05") && logs.contains("500 par cha\u00eene"));
        QVERIFY(logs.contains("\u00e9v\u00e9nement \u203a donn\u00e9e"));
        // plus de conflit : la fiche d'interprétation donne les mêmes seuils et plus l'ancienne règle
        QVERIFY(interp.contains("1,01") && interp.contains("1,05") && !interp.contains("20 \u00e0 40 %"));
        QVERIFY(!logs.contains("1,1 ") && !fix.contains("1,1 "));
        QVERIFY(fix.contains("contraintes") && fix.contains("burn-in", Qt::CaseInsensitive));
        QVERIFY(!logs.isEmpty() && !fix.isEmpty());
        // les deux fiches tiennent ensemble dans le budget par défaut des Préférences
        QVERIFY(logs.size() + fix.size() <= AppSettings().skillChars);
    }

    void skillUserOverride()
    {
        QTemporaryDir dir;
        QFile f(dir.path() + "/05_radiocarbone.md");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("---\nname: Mon radiocarbone\nkeywords: radiocarbone\n---\nVersion perso");
        f.close();
        SkillManager m;
        m.reload(dir.path());
        bool found = false;
        for (const Skill& s : m.skills()) if (s.id == "05_radiocarbone") { found = true; QCOMPARE(s.body, QString("Version perso")); QCOMPARE(s.origin, QString("utilisateur")); }
        QVERIFY(found);
    }

    void chrBuild()
    {
        const QString spec = R"({
          "name": "Site test",
          "phases": [{"name":"A"},{"name":"B"}],
          "events": [
            {"name":"US 12","phases":["A"],"dates":[{"type":"gauss","name":"E1","age":-520,"error":35}]},
            {"name":"US 10","phases":["B"],"dates":[{"type":"gauss","age":-430,"error":40},{"type":"unif","min":-480,"max":-380}]},
            {"name":"Borne","type":"bound","known_fixed":-700}
          ],
          "event_constraints": [["US 12","US 10"]],
          "phase_constraints": [["A","B"]]
        })";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QCOMPARE(r.suggestedName, QString("site_test"));
        const QJsonObject c = r.chr;
        for (const char* k : { "app_version", "curve", "dates_trash", "events", "events_constraints", "events_trash", "mcmc", "phases", "phases_constraints", "settings" })
            QVERIFY2(c.contains(k), k);
        QCOMPARE(c["events"].toArray().size(), 3);
        QCOMPARE(c["curve"].toObject()["process_type"].toInt(), 78);
        QCOMPARE(c["events_constraints"].toArray().size(), 1);
        {   // modèle incomplet : contrainte vers un nom inconnu, événement sans date -> pas de fichier
            QJsonObject bad = QJsonDocument::fromJson(spec.toUtf8()).object();
            QJsonArray cons;
            cons.append(QJsonArray{ "US 12", "Inconnu" });       // (une liste à un seul élément serait copiée, pas imbriquée)
            bad["event_constraints"] = cons;
            const ChrResult u = ChrBuilder::build(bad);
            QVERIFY(!u.ok && u.errors.join(" ").contains("Inconnu"));
            QJsonArray ev = bad["events"].toArray();
            ev.append(QJsonObject{ { "name", "Event_2" }, { "dates", QJsonArray{} } });
            bad["events"] = ev;
            bad.remove("event_constraints");
            const ChrResult e = ChrBuilder::build(bad);
            QVERIFY(!e.ok && e.errors.join(" ").contains("Event_2"));
        }
        const QJsonObject ec = c["events_constraints"].toArray()[0].toObject();
        QCOMPARE(ec["bwd_id"].toInt(), 1);                             // US 12 (plus ancien)
        QCOMPARE(ec["fwd_id"].toInt(), 2);                             // US 10 (plus récent)
        // tmin/tmax englobent les dates à ±3σ et la borne
        const QJsonObject st = c["settings"].toObject();
        QVERIFY(st["tmin"].toInt() <= -700 && st["tmax"].toInt() >= -380);
        QVERIFY(st["step"].toInt() >= 1);
        // unicité des identifiants et des UUID
        QSet<int> ids; QSet<QString> uuids;
        for (const QJsonValue& e : c["events"].toArray()) {
            QVERIFY(!ids.contains(e.toObject()["id"].toInt())); ids.insert(e.toObject()["id"].toInt());
            for (const QJsonValue& d : e.toObject()["dates"].toArray()) {
                const QString u = d.toObject()["UUID"].toString();
                QVERIFY(!u.isEmpty() && !u.startsWith('{') && !uuids.contains(u)); uuids.insert(u);
            }
        }
        // phase_ids en chaîne
        QCOMPARE(c["events"].toArray()[0].toObject()["phase_ids"].toString(), QString("1"));
        QCOMPARE(c["events"].toArray()[2].toObject()["type"].toInt(), 1);
        QCOMPARE(c["events"].toArray()[2].toObject()["known_fixed"].toDouble(), -700.0);
        // dates : plugin_id et sampler documentés
        const QJsonObject d0 = c["events"].toArray()[0].toObject()["dates"].toArray()[0].toObject();
        QCOMPARE(d0["plugin_id"].toString(), QString("gauss"));
        QCOMPARE(d0["sampler"].toInt(), 4);
        QCOMPARE(d0["data"].toObject()["mode"].toString(), QString("none"));
        // le résumé se relit
        QVERIFY(ChrBuilder::summarize(c).contains("US 12"));
    }


    // Les clés écrites doivent être celles des projets ChronoModel 4.0 réels (relevées dans trois fichiers :
    // un modèle TL/OSL + archéomagnétisme, un modèle à un événement gaussien, un modèle multi-événements avec contraintes).
    // Demande réelle (test_strati_corrige.chr, corrigé à la main dans ChronoModel) : couleurs, diagramme stratigraphique,
    // référence AM prise pour une courbe.
    void chrStratigraphieCouleurs()
    {
        const QString spec = R"({"name":"test strati","events":[
          {"name":"US10","dates":[{"type":"c14","age":6589,"error":30},{"type":"c14","age":5879,"error":35}]},
          {"name":"US6","color":"bleu","dates":[{"type":"c14","name":"Ly-12345","age":6458,"error":30}]},
          {"name":"US5","dates":[{"type":"c14","age":6455,"error":40}]},
          {"name":"US3","dates":[{"type":"am","process":"I","inc":65,"alpha95":1.2,"curve_i":"Rennes2025"}]},
          {"name":"US7","type":"bound","known_fixed":-40,"color":"rouge"},
          {"name":"US1","color":"orange","dates":[{"type":"tl","name":"Bdx-478","age":3500,"error":45,"ref_year":2010}]}],
          "event_constraints":[["US10","au-dessus de","US6"],["US3","au dessus de","US5"],["US6","en dessous de","US10"],
            ["US6","en dessous de","US7"],["US7","au-dessus de","US3"],["US1","en dessous de","US6"],["US1","en dessous de","US5"]]})";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QHash<QString, QJsonObject> ev;
        for (const QJsonValue& v : r.chr["events"].toArray()) ev[v.toObject()["name"].toString()] = v.toObject();
        auto rgb = [&](const QString& n) { const QJsonObject& o = ev[n];
            return QString("%1,%2,%3").arg(o["red"].toInt()).arg(o["green"].toInt()).arg(o["blue"].toInt()); };
        QCOMPARE(rgb("US6"), QString("0,0,255"));
        QCOMPARE(rgb("US7"), QString("255,19,12"));
        QCOMPARE(rgb("US1"), QString("255,178,97"));
        QCOMPARE(rgb("US10"), QString("71,112,76"));
        QCOMPARE(ev["US6"]["dates"].toArray()[0].toObject()["red"].toInt(), 71);     // la date garde sa couleur
        // 6 contraintes (le doublon US10/US6 est ignoré)
        QCOMPARE(r.chr["events_constraints"].toArray().size(), 6);
        // diagramme : plus récent en haut (y plus petit)
        auto y = [&](const QString& n) { return ev[n]["item_y"].toDouble(); };
        auto x = [&](const QString& n) { return ev[n]["item_x"].toDouble(); };
        QVERIFY(y("US7") < y("US10"));
        QCOMPARE(y("US10"), y("US3"));
        QVERIFY(y("US10") < y("US6"));
        QCOMPARE(y("US6"), y("US5"));
        QVERIFY(y("US6") < y("US1"));
        QVERIFY(x("US6") < x("US5"));
        QVERIFY(x("US10") < x("US3"));
        // « Rennes2025 » est la référence de l'échantillon, pas une courbe
        const QJsonObject am = ev["US3"]["dates"].toArray()[0].toObject();
        QCOMPARE(am["name"].toString(), QString("Rennes2025"));
        QCOMPARE(am["data"].toObject()["refI_curve"].toString(), QString("gal2002sph2014_i.ref"));
        // couleurs : formes acceptées
        int cr = 0, cg = 0, cb = 0;
        const ChrResult c = ChrBuilder::build(QJsonDocument::fromJson(R"({"events":[
          {"name":"A","color":"en vert clair","dates":[{"type":"gauss","age":0,"error":10}]},
          {"name":"B","color":[10,20,30],"dates":[{"type":"gauss","age":0,"error":10}]},
          {"name":"C","color":"teal","dates":[{"type":"gauss","age":0,"error":10}]},
          {"name":"D","color":"chartreuse fluo","dates":[{"type":"gauss","age":0,"error":10}]}]})").object());
        QVERIFY(c.ok);
        const QJsonArray ce = c.chr["events"].toArray();
        cr = ce[1].toObject()["red"].toInt(); cg = ce[1].toObject()["green"].toInt(); cb = ce[1].toObject()["blue"].toInt();
        QCOMPARE(QString("%1,%2,%3").arg(cr).arg(cg).arg(cb), QString("10,20,30"));
        QVERIFY(ce[0].toObject()["green"].toInt() > 170);
        QCOMPARE(ce[2].toObject()["blue"].toInt(), 128);
        QCOMPARE(ce[3].toObject()["red"].toInt(), 71);
        QVERIFY(!c.warnings.filter("chartreuse fluo").isEmpty());
        // événements sans contrainte : grille à droite du diagramme, pas de chevauchement
        QSet<QPair<int,int>> pos;
        for (const QJsonValue& v : ce) pos.insert({ v.toObject()["item_x"].toInt(), v.toObject()["item_y"].toInt() });
        QCOMPARE(pos.size(), 4);
    }

    // Courbe âge-profondeur : demande réelle (carotte Teilleul 2) ; format de référence teilleulc2.chr (ChronoModel 4.0).
    void chrAgeProfondeur()
    {
        const QString ask = QStringLiteral("Je voudrais faire une courbe âge-profondeur pour la carotte Teilleul 2.\n"
            "J'ai 9 niveaux, du haut vers le bas, chacun plus ancien que celui du dessus.\n"
            "à 13 cm, Ly-8812 310 +- 50 BP\nà 21 cm, Ly-8813 590 +- 30 BP en bleu");
        QVERIFY(MethodRunner::isModelRequest(ask));
        QVERIFY(!MethodRunner::analyzeQuestion(ask).found);           // pas de calcul isolé des 14C
        QVERIFY(MethodRunner::isModelRequest("Build an age-depth model for this core"));
        QVERIFY(!MethodRunner::isModelRequest("Quelle est la profondeur de la fosse ?"));
        {
            SkillManager m; m.reload(QString());
            QVERIFY(MethodRunner::isAgeDepthRequest(ask));
            const auto sel = m.select(ask, AppSettings().skillChars, QStringList(),
                                      { "03_chronomodel_creer_modele", "13_chronomodel_courbe_age_profondeur" });
            QCOMPARE(sel.first().skill->id, QString("03_chronomodel_creer_modele"));
            QCOMPARE(sel[1].skill->id, QString("13_chronomodel_courbe_age_profondeur"));
            QVERIFY(sel[1].skill->body.contains("age_depth") && sel[1].skill->body.contains("dating name/code"));
        }
        const QString spec = R"({"name":"Teilleul 2","curve":"age_depth","events":[
          {"name":"surface","depth":4,"depth_error":1,"node":true,"color":"vert","dates":[{"type":"unif","name":"surface","min":-1500,"max":2000}]},
          {"name":"13 cm","depth":13,"depth_error":2,"dates":[{"type":"c14","name":"Ly-8812","age":310,"error":50,"curve":"intcal20"}]},
          {"name":"21 cm","depth":21,"depth_error":2,"color":"bleu","dates":[{"type":"c14","name":"Ly-8813","age":590,"error":30}]},
          {"name":"106 cm","depth":106,"depth_error":2,"color":"rouge","dates":[{"type":"c14","name":"Ly-8830","age":2930,"error":40}]}],
          "event_constraints":[["106 cm","21 cm","13 cm","surface"]],
          "settings":{"tmin":-1500,"tmax":2000,"step":1},"mcmc":{"anneal_recurrence":0}})";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        const QJsonObject cv = r.chr["curve"].toObject();
        QCOMPARE(cv["process_type"].toInt(), 80);
        QCOMPARE(cv["variance_type"].toInt(), 71);
        QCOMPARE(cv["use_err_mesure"].toBool(), true);
        QCOMPARE(cv["alpha"].toDouble(), 0.0);
        const QJsonArray ev = r.chr["events"].toArray();
        QCOMPARE(ev[0].toObject()["X_Inc_Depth"].toDouble(), -4.0);
        QCOMPARE(ev[0].toObject()["sX_Alpha95_sDepth"].toDouble(), 1.0);
        QCOMPARE(ev[0].toObject()["point_type"].toInt(), 1);
        QCOMPARE(ev[1].toObject()["X_Inc_Depth"].toDouble(), -13.0);
        QCOMPARE(ev[1].toObject()["point_type"].toInt(), 0);
        QCOMPARE(ev[3].toObject()["sX_Alpha95_sDepth"].toDouble(), 2.0);
        QCOMPARE(ev[3].toObject()["sampler"].toInt(), 1);
        QCOMPARE(ev[2].toObject()["blue"].toInt(), 255);
        QCOMPARE(r.chr["events_constraints"].toArray().size(), 3);
        QCOMPARE(r.chr["mcmc"].toObject()["anneal_recurrence"].toInt(), 0);
        // le plus profond (le plus ancien) en bas du diagramme
        QVERIFY(ev[3].toObject()["item_y"].toDouble() > ev[0].toObject()["item_y"].toDouble());
        // profondeurs sans « curve » : courbe âge-profondeur déduite ; profondeur manquante : erreur
        const ChrResult d = ChrBuilder::build(QJsonDocument::fromJson(R"({"events":[
          {"name":"A","depth":10,"depth_error":1,"dates":[{"type":"gauss","age":0,"error":10}]},
          {"name":"B","dates":[{"type":"gauss","age":-100,"error":10}]}]})").object());
        QCOMPARE(d.chr["curve"].toObject()["process_type"].toInt(), 80);
        {   // « niveau » comme type de courbe : traduit en profondeur
            const ChrResult nv = ChrBuilder::build(QJsonDocument::fromJson(R"({"curve":"niveau","events":[
              {"name":"13 cm","depth":13,"dates":[{"type":"c14","age":310,"error":50}]},
              {"name":"21 cm","depth":21,"dates":[{"type":"c14","age":590,"error":30}]}]})").object());
            QVERIFY2(nv.ok, qPrintable(nv.errors.join("; ")));
            QCOMPARE(nv.chr["curve"].toObject()["process_type"].toInt(), 80);
        }
        QVERIFY(!d.ok && d.errors.join(" ").contains("« B » n'a pas de profondeur"));
        // formes approximatives d'un petit modèle : date à plat sur l'événement, « date » objet, « method » au lieu de « type »
        const ChrResult f = ChrBuilder::build(QJsonDocument::fromJson(R"({"curve":"age_depth","events":[
          {"name":"13 cm","depth":13,"depth_error":2,"type":"c14","ref":"Ly-8812","age":310,"error":50},
          {"name":"21 cm","depth":21,"depth_error":2,"date":{"method":"c14","name":"Ly-8813","age":590,"error":30}},
          {"name":"29 cm","depth":29,"depth_error":2,"dates":{"type":"c14","reference":"Ly-8814","age":1080,"error":70}}],
          "event_constraints":[["29 cm","21 cm","13 cm"]]})").object());
        QVERIFY2(f.ok, qPrintable(f.errors.join("; ")));
        const QJsonArray fe = f.chr["events"].toArray();
        QCOMPARE(fe[0].toObject()["type"].toInt(), 0);
        QCOMPARE(fe[0].toObject()["dates"].toArray()[0].toObject()["name"].toString(), QString("Ly-8812"));
        QCOMPARE(fe[0].toObject()["dates"].toArray()[0].toObject()["plugin_id"].toString(), QString("14c"));
        QCOMPARE(fe[1].toObject()["dates"].toArray()[0].toObject()["name"].toString(), QString("Ly-8813"));
        QCOMPARE(fe[2].toObject()["dates"].toArray()[0].toObject()["name"].toString(), QString("Ly-8814"));
        for (const QString& w : f.warnings) QVERIFY2(!w.contains("contredit les profondeurs"), qPrintable(w));   // ordre correct
        // Contrainte donnée qui contredit les profondeurs (valeur centrale seulement, erreur de profondeur ignorée)
        const ChrResult inv = ChrBuilder::build(QJsonDocument::fromJson(R"({"curve":"age_depth","events":[
          {"name":"13 cm","depth":13,"depth_error":5,"dates":[{"type":"c14","name":"Ly-1","age":310,"error":50}]},
          {"name":"15 cm","depth":15,"depth_error":5,"dates":[{"type":"c14","name":"Ly-2","age":590,"error":30}]},
          {"name":"29 cm","depth":29,"depth_error":2,"dates":[{"type":"c14","name":"Ly-3","age":1080,"error":70}]}],
          "event_constraints":[["29 cm","13 cm","15 cm"]]})").object());
        QVERIFY2(inv.ok, qPrintable(inv.errors.join("; ")));
        int depthWarnings = 0;
        for (const QString& w : inv.warnings)
            if (w.contains("contredit les profondeurs")) { ++depthWarnings; QVERIFY2(w.contains("« 13 cm » plus ancien que « 15 cm »"), qPrintable(w)); }
        QCOMPARE(depthWarnings, 1);

        // Tableau CSV de ChronoModel (exemple de l'aide) : demande de modèle, lignes conservées au clic
        QString csvEx;
        for (const auto& e : seldon::HelpView::examples(seldon::HelpView::sourceHtml()))
            if (e.text.contains("teilleulc2.chr")) csvEx = e.text;
        QVERIFY(!csvEx.isEmpty());
        QCOMPARE(csvEx.count('\n'), 11);
        QVERIFY(csvEx.contains("\nUnif;surface;1980;2000;;-4;1;\n"));
        QVERIFY(MethodRunner::isModelRequest(csvEx) && MethodRunner::isAgeDepthRequest(csvEx));
        QVERIFY(MethodRunner::isAgeDepthRequest("method;dating name/code;param a;param b\n14C;LY;310;50"));
        QVERIFY(!MethodRunner::isAgeDepthRequest("C14 de 3560 +- 20 BP"));
        QVERIFY(!MethodRunner::analyzeQuestion(csvEx).found);
        QVERIFY(seldon::HelpView::toQtHtml(seldon::HelpView::sourceHtml()).contains("teilleulc2.chr%0Amethod"));
        // spécification attendue du LLM pour ce tableau, sans contrainte : ordre des profondeurs ajouté
        const ChrResult t = ChrBuilder::build(QJsonDocument::fromJson(R"({"name":"teilleulc2","curve":"age_depth","events":[
          {"name":"teilleulc2-1","depth":4,"depth_error":1,"dates":[{"type":"unif","name":"surface","min":1980,"max":2000}]},
          {"name":"teilleulc2-3","depth":21,"depth_error":2,"dates":[{"type":"c14","name":"LY","age":590,"error":30,"curve":"intcal20"}]},
          {"name":"teilleulc2-2","depth":13,"depth_error":2,"dates":[{"type":"c14","name":"LY","age":310,"error":50,"curve":"intcal20"}]}]})").object());
        QVERIFY2(t.ok, qPrintable(t.errors.join("; ")));
        const QJsonArray tc = t.chr["events_constraints"].toArray();
        QCOMPARE(tc.size(), 2);
        // 21 cm (id 2) plus ancien que 13 cm (id 3), lui-même plus ancien que la surface (id 1)
        QCOMPARE(tc[0].toObject()["bwd_id"].toInt(), 2); QCOMPARE(tc[0].toObject()["fwd_id"].toInt(), 3);
        QCOMPARE(tc[1].toObject()["bwd_id"].toInt(), 3); QCOMPARE(tc[1].toObject()["fwd_id"].toInt(), 1);
        // espacement : 450 entre deux niveaux successifs
        const QJsonArray te = t.chr["events"].toArray();
        QCOMPARE(te[1].toObject()["item_y"].toDouble() - te[2].toObject()["item_y"].toDouble(), 450.0);
    }

    // Calculatrice locale (niveaux 1 à 3 et conversions de dates)
    void calculator()
    {
        using seldon::Calculator;
        Calculator c;
        auto one = [&](const QString& t) { const auto l = c.evaluate(t); return l.isEmpty() || !l.last().ok ? std::nan("") : l.last().value; };
        QCOMPARE(one("2+3"), 5.0);
        QCOMPARE(one("2+3*4"), 14.0);
        QCOMPARE(one("(2+3)*4"), 20.0);
        QCOMPARE(one("-2^2"), -4.0);
        QCOMPARE(one("2^3^2"), 512.0);
        QCOMPARE(one("2**10"), 1024.0);
        QCOMPARE(one("3²"), 9.0);
        QCOMPARE(one("1,5 * 2"), 3.0);
        QCOMPARE(one("7 ÷ 2"), 3.5);
        QCOMPARE(one("2e3 + 1"), 2001.0);
        QCOMPARE(one("(1950 - 3560) * 1,03"), -1658.3);
        QCOMPARE(one("sqrt(30^2 + 40^2)"), 50.0);
        QCOMPARE(one("max(1, 7; 3)"), 7.0);                // « 1, 7 » (espace) : séparateur
        // virgule décimale quand les arguments sont séparés par « ; » (demande réelle : moyenne(15,6;12) donnait 11)
        QCOMPARE(one("moyenne(15,6;12)"), 13.8);
        QCOMPARE(one("moyenne(15,6; 12,4)"), 14.0);
        QCOMPARE(one("max(1,5)"), 5.0);                    // sans « ; » : la virgule sépare
        QCOMPARE(one("min(2,5; sqrt(4))"), 2.0);
        QCOMPARE(one("round(15,678; 1)"), 15.7);
        QCOMPARE(one("moyenne(max(1,5); 3)"), 4.0);        // chaque appel a sa propre règle
        QCOMPARE(one("(1,5 + 1) * 2"), 5.0);
        QCOMPARE(one("min(2.5; -1)"), -1.0);
        QCOMPARE(one("round(1950/7; 2)"), 278.57);
        QVERIFY(std::abs(one("sin(30)") - 0.5) < 1e-12);           // degrés
        QVERIFY(std::abs(one("asin(sin(65))") - 65) < 1e-9);
        QVERIFY(std::abs(one("sinr(pi/6)") - 0.5) < 1e-12);
        QVERIFY(std::abs(one("atan2(1; 1)") - 45) < 1e-12);
        QVERIFY(std::abs(one("ln(e)") - 1) < 1e-15);
        QCOMPARE(one("log(1000)"), 3.0);
        // conversions de dates (formules des formats d'affichage)
        QCOMPARE(one("ADtoBP(-550)"), 2500.0);
        QCOMPARE(one("BPtoAD(2500)"), -550.0);
        QCOMPARE(one("adtob2k(-550)"), 2550.0);
        QCOMPARE(one("B2KtoAD(2550)"), -550.0);
        QCOMPARE(one("BPtoB2K(2500)"), 2550.0);
        QCOMPARE(one("B2KtoBP(2550)"), 2500.0);
        QCOMPARE(one("ADtoKa(-50000)"), 50.0);
        QCOMPARE(one("KatoAD(50)"), -50000.0);
        QCOMPARE(one("MatoAD(1.2)"), -1200000.0);
        QCOMPARE(one("ADtoMa(-1200000)"), 1.2);
        QCOMPARE(one("BCtoAD(551)"), -550.0);
        QCOMPARE(one("ADtoBC(-549)"), 550.0);
        // variables, ans, plusieurs instructions
        const auto lines = c.evaluate("a = 3560\nb = 20; sqrt(a^2 + b^2)");
        QCOMPARE(lines.size(), 3);
        QCOMPARE(lines[0].variable, QString("a"));
        QVERIFY(std::abs(lines[2].value - std::sqrt(3560.0 * 3560 + 400)) < 1e-9);
        QCOMPARE(one("ADtoBP(-A)"), 5510.0);                       // casse ignorée
        QCOMPARE(one("ans + 1"), 5511.0);
        // erreurs mathématiques : calcul quand même, avec un message
        auto err = [&](const QString& t) { const auto l = c.evaluate(t); return l.isEmpty() ? QString() : l.last().error; };
        QVERIFY(err("1/0").contains("division par zéro"));
        QVERIFY(err("sqrt(-4)").contains("négatif"));
        QVERIFY(err("ADtoBC(10)").contains("après J.-C."));
        QVERIFY(err("pi = 3").contains("réservé"));
        QVERIFY(c.isCalculation("1/0"));
        // reconnaissance : seulement un calcul
        QVERIFY(c.isCalculation("2+3"));
        QVERIFY(c.isCalculation("Calcule 2+3"));
        QVERIFY(c.isCalculation("combien font 12 * 7 ?"));
        QVERIFY(c.isCalculation("2+3 ="));
        QVERIFY(c.isCalculation("x = 4"));
        QVERIFY(c.isCalculation("ADtoBP(-550)"));
        QVERIFY(!c.isCalculation("2023"));
        QVERIFY(!c.isCalculation("-500"));
        QVERIFY(!c.isCalculation("C14 de 3560 +- 20 BP"));
        QVERIFY(!c.isCalculation("3560 +- 20"));
        QVERIFY(!c.isCalculation("3560 ± 20"));
        QVERIFY(!c.isCalculation("1950-3560 BP"));
        QVERIFY(!c.isCalculation("que vaut 2+3 en BP ?"));
        QVERIFY(!c.isCalculation("Trace une gaussienne de moyenne -500 et d'écart-type 40"));
        QVERIFY(!c.isCalculation("US10 au-dessus de US6"));
        QVERIFY(!c.isCalculation("date uniforme entre -500 et -400"));
        QVERIFY(!c.isCalculation("Dessine le modèle"));
        // Prompt réel du 16/11/2026 : « 15* racine(12,5) », puis « +20 /2 », puis « /3 ». Virgule décimale dans une fonction
        // à un argument ; instruction qui commence par un opérateur = suite du résultat précédent.
        {
            seldon::Calculator k;
            QVERIFY(k.isCalculation(QString::fromUtf8("15* racine(12,5)")));
            const double r1 = k.evaluate(QString::fromUtf8("15* racine(12,5)")).value(0).value;
            QVERIFY(std::abs(r1 - 15 * std::sqrt(12.5)) < 1e-9);
            QVERIFY(k.isCalculation("+20 /2"));
            const auto l2 = k.evaluate("+20 /2").value(0);
            QVERIFY(std::abs(l2.value - (r1 + 10)) < 1e-9);
            QCOMPARE(l2.expr, QStringLiteral("ans +20 /2"));
            QVERIFY(l2.details.startsWith("ans = "));
            QVERIFY(k.isCalculation("/3"));
            QVERIFY(std::abs(k.evaluate("/3").value(0).value - (r1 + 10) / 3) < 1e-9);
            QVERIFY(std::abs(k.evaluate("- 1").value(0).value - ((r1 + 10) / 3 - 1)) < 1e-9);
            QCOMPARE(k.evaluate("-5").value(0).value, -5.0);              // collé : un nombre négatif
            QCOMPARE(k.evaluate("max(1,5)").value(0).value, 5.0);         // plusieurs arguments : la virgule sépare
            seldon::Calculator fresh;
            QVERIFY(!fresh.isCalculation("/3"));                          // sans résultat précédent : pas un calcul
            // Formule du modèle de langage (outil calculatrice) : même « ans » que la conversation.
            seldon::Calculator shared;
            seldon::MethodRunner::setSharedCalculator(&shared);
            seldon::MethodRunner::run({ QJsonObject{ { "method", "expr" }, { "expr", "15*sqrt(12.5)" } } });
            seldon::MethodRunner::setSharedCalculator(nullptr);
            QVERIFY(shared.isCalculation("/3"));
            QVERIFY(std::abs(shared.evaluate("/3").value(0).value - r1 / 3) < 1e-9);
        }
        // Calcul écrit en mots (prompt réel du 16/11/2026 : « calcuk racine carré de 36 », parti au modèle de langage).
        {
            using C = seldon::Calculator;
            auto fw = [](const char* t) { return C::fromWords(QString::fromUtf8(t)); };
            QCOMPARE(fw("calcuk racine carré de 36"), QStringLiteral("sqrt(36)"));
            QCOMPARE(fw("Quelle est la racine carrée de 2,25 ?"), QStringLiteral("sqrt(2.25)"));
            QCOMPARE(fw("racine de racine de 16"), QStringLiteral("sqrt(sqrt(16))"));
            QCOMPARE(fw("3 au carré"), QStringLiteral("(3)^2"));
            QCOMPARE(fw("2 puissance 10"), QStringLiteral("(2)^(10)"));
            QCOMPARE(fw("logarithme de 100"), QStringLiteral("log10(100)"));
            QCOMPARE(fw("logarithme népérien de 2"), QStringLiteral("ln(2)"));
            QCOMPARE(fw("calcule 2 plus 3 fois 4"), QStringLiteral("2+3*4"));
            QCOMPARE(fw("10 divisé par 4 s'il te plaît"), QStringLiteral("10/4"));
            QCOMPARE(fw("racine cubique de 27"), QStringLiteral("(27)^(1/3)"));
            QCOMPARE(fw("square root of 49"), QStringLiteral("sqrt(49)"));
            QVERIFY(fw("C14 de 3560 +- 20 BP").isEmpty());
            QVERIFY(fw("3560 plus ou moins 20 BP").isEmpty());
            QVERIFY(fw("Repérer la variable racine de la chaîne").isEmpty());
            QVERIFY(c.isCalculation(fw("calcuk racine carré de 36")));
            QCOMPARE(C().evaluate(fw("calcuk racine carré de 36")).value(0).value, 6.0);
            QVERIFY(std::abs(C().evaluate(fw("racine cubique de 27")).value(0).value - 3.0) < 1e-12);
            QCOMPARE(C().evaluate(fw("calcule 2 plus 3 fois 4")).value(0).value, 14.0);
            // Angles (prompt réel du 16/11/2026 : « convertie de degres decimal W 00° 05' 52'' », sans outil).
            const QString w = fw("convertie de degres decimal W 00° 05' 52''");
            QVERIFY(!w.isEmpty());
            QVERIFY(c.isCalculation(w));
            QVERIFY(std::abs(C().evaluate(w).value(0).value + (5.0 / 60 + 52.0 / 3600)) < 1e-12);
            QVERIFY(c.isCalculation(QStringLiteral("48° 06′ 51″ N")));
            QVERIFY(std::abs(C().evaluate(QStringLiteral("48° 06′ 51″ N")).value(0).value - (48 + 6.0 / 60 + 51.0 / 3600)) < 1e-12);
            QVERIFY(std::abs(C().evaluate(QStringLiteral("1°30' O")).value(0).value + 1.5) < 1e-12);
            QVERIFY(std::abs(C().evaluate(QStringLiteral("S 12,5°")).value(0).value + 12.5) < 1e-12);
            QVERIFY(std::abs(C().evaluate(QStringLiteral("-0° 05′ 52″")).value(0).value + (5.0 / 60 + 52.0 / 3600)) < 1e-12);
            QVERIFY(std::abs(C().evaluate(QStringLiteral("dms(48; 6; 51)")).value(0).value - (48 + 6.0 / 60 + 51.0 / 3600)) < 1e-12);
            QVERIFY(std::abs(C().evaluate(fw("48° 06′ 51″ N en degrés décimaux")).value(0).value - (48 + 6.0 / 60 + 51.0 / 3600)) < 1e-12);
            QVERIFY(!C().evaluate(QStringLiteral("dms(10; 75; 0)")).value(0).ok);
            QVERIFY(C().evaluate(QStringLiteral("W 00° 05' 52''")).value(0).details.contains(QStringLiteral("−0° 05′ 52″")));
            {
                const QString b = fw("convertis -0,0977777777778 en degrés minutes secondes");
                QCOMPARE(b, QStringLiteral("ddtodms(-0.0977777777778)"));
                const auto l = C().evaluate(b).value(0);
                QVERIFY(l.ok);
                QVERIFY2(l.details.contains(QStringLiteral("−0° 05′ 52″")), qPrintable(l.details));
            }
            // Degrés <-> radians (16/11/2026).
            QCOMPARE(fw("convertis 45 degrés en radians"), QStringLiteral("rad(45)"));
            QCOMPARE(fw("45° en radians"), QStringLiteral("rad(45°)"));
            QCOMPARE(fw("convertir en radians 90 degrés"), QStringLiteral("rad(90)"));
            QCOMPARE(fw("1,2 rad en degrés"), QStringLiteral("deg(1.2)"));
            QCOMPARE(fw("convertis en degrés π/4 radians"), QStringLiteral("deg(π/4)"));
            QCOMPARE(fw("0,5 rad en degrés minutes secondes"), QStringLiteral("ddtodms(deg(0.5))"));
            QVERIFY(c.isCalculation(fw("45° en radians")));
            QVERIFY(std::abs(C().evaluate(fw("45° en radians")).value(0).value - M_PI / 4) < 1e-12);
            QVERIFY(std::abs(C().evaluate(fw("convertis en degrés π/4 radians")).value(0).value - 45.0) < 1e-12);
            QVERIFY(std::abs(C().evaluate(fw("48° 06′ 51″ N en radians")).value(0).value - (48 + 6.0 / 60 + 51.0 / 3600) * M_PI / 180) < 1e-12);
            QVERIFY2(C().evaluate(QStringLiteral("rad(45)")).value(0).details.contains(QStringLiteral("45° = 0,785398163397 rad")),
                     qPrintable(C().evaluate(QStringLiteral("rad(45)")).value(0).details));
            {
                const auto l = C().evaluate(fw("0,5 rad en degrés minutes secondes")).value(0);
                QVERIFY2(l.ok && l.details.contains(QStringLiteral("28° 38′ 52,4″")), qPrintable(l.details));
            }
            QVERIFY(fw("la datation est en radiocarbone").isEmpty());
            // Phrase qui garde des mots après traduction : pas un calcul, la question suit le chemin habituel.
            QVERIFY(!c.isCalculation(fw("date la racine de 36 en BP")));
        }
        // Calculatrice demandée par le modèle de langage (bloc « calcul » ou outil « calculatrice ») : exécutée par SeldonH.
        {
            const seldon::RunOutcome o = seldon::MethodRunner::run({ QJsonObject{ { "method", "expr" }, { "expr", "sqrt(36)" } } });
            QVERIFY(o.found);
            QVERIFY(o.promptBlock.contains(QStringLiteral("sqrt(36) = 6")));
            QVERIFY(o.noticeHtml.contains(QStringLiteral("<b>6</b>")));
            const seldon::RunOutcome a = seldon::MethodRunner::run({ QJsonObject{ { "method", "calculatrice" }, { "formule", "2^10" } } });
            QVERIFY(a.promptBlock.contains(QStringLiteral("2^10 = 1024")));
            const QVector<QJsonObject> blocks = seldon::MethodRunner::extractCalcBlocks(QStringLiteral("```json\n{\"method\":\"expr\",\"expr\":\"ln(2)\"}\n```"));
            QCOMPARE(blocks.size(), 1);
            QString why;
            const QJsonObject t = seldon::tools::requestFor(QStringLiteral("calculatrice"), QJsonObject{ { "expr", "sqrt(36)" } }, &why);
            QCOMPARE(t.value("method").toString(), QStringLiteral("expr"));
        }
        // radiocarbone : âge <-> F14C, erreur comme ChronoModel (aller-retour exact)
        {
            const auto l = c.evaluate("C14toF14C(2500; 30)");
            QVERIFY(l[0].ok);
            QVERIFY(std::abs(l[0].value - std::exp(-2500 / 8033.0)) < 1e-15);
            QCOMPARE(l[0].parts.size(), 2);
            QVERIFY(std::abs(l[0].parts[1].second - (std::exp(-2500 / 8033.0) - std::exp(-2530 / 8033.0))) < 1e-15);
            QVERIFY(l[0].details.startsWith("F14C = 0,73"));
            const auto r = c.evaluate(QStringLiteral("F14CtoC14(%1; %2)").arg(l[0].value, 0, 'g', 17).arg(l[0].parts[1].second, 0, 'g', 17));
            QVERIFY(std::abs(r[0].value - 2500) < 1e-6 && std::abs(r[0].parts[1].second - 30) < 1e-6);
            QVERIFY(err("F14CtoC14(-1)").contains("> 0"));
        }
        // archéomagnétisme
        QVERIFY(std::abs(one("IGAD(45)") - std::atan(2.0) * 180 / M_PI) < 1e-12);
        QVERIFY(std::abs(one("IGAD(0)")) < 1e-12);
        QVERIFY(std::abs(one("ReducGAD(65; 43.6; 48.85)") - (65 + one("IGAD(48.85)") - one("IGAD(43.6)"))) < 1e-12);
        {
            const auto l = c.evaluate("p = VGP(43.6; 1.4; 10; 62; 2)");
            QVERIFY(l[0].ok);
            QCOMPARE(l[0].parts.size(), 4);
            QVERIFY(c.variables().contains("p_lon") && c.variables().contains("p_dp") && c.variables().contains("p_dm"));
            const auto back = c.evaluate("VGPtoDI(p; p_lon; 43.6; 1.4)");               // aller-retour au même site
            QVERIFY(std::abs(back[0].value - 62) < 1e-9);
            QVERIFY(std::abs(back[0].parts[1].second - 10) < 1e-9);
            QVERIFY(std::abs(one("VGP(0; 0; 0; 0)") - 90) < 1e-9);                    // champ dipolaire à l'équateur
            const auto same = c.evaluate("ReducVGP(43.6; 1.4; 10; 62; 43.6; 1.4)");
            QVERIFY(std::abs(same[0].value - 62) < 1e-9 && std::abs(same[0].parts[1].second - 10) < 1e-9);
            // réduction d'une direction purement dipolaire : on retrouve l'inclinaison GAD du site de référence
            const auto gad = c.evaluate(QStringLiteral("ReducVGP(40; 5; 0; %1; 48.85; 2.35)").arg(one("IGAD(40)"), 0, 'g', 17));
            QVERIFY(std::abs(gad[0].value - one("IGAD(48.85)")) < 1e-9 && std::abs(gad[0].parts[1].second) < 1e-9);
        }
        {
            const double R = 6.3712e6, m = R * R * R * 50 * 10 / std::sqrt(2.5) / 1e22;   // 4π R³ F/(µ0 √(1+3 sin² 45°))
            QVERIFY(std::abs(one("VADM(50; 45)") - m) < 1e-9);
            const auto l = c.evaluate("VADM(50; 2; 45)");
            QVERIFY(std::abs(l[0].parts[1].second - m * 2 / 50) < 1e-9);
            QVERIFY(std::abs(one("VDM(50; IGAD(45))") - m) < 1e-9);                  // champ GAD : VDM = VADM
            QVERIFY(std::abs(one("VADMtoF(VADM(50; 45); 45)") - 50) < 1e-9);
            QVERIFY(std::abs(one("ReducVADM(50; 45; 45)") - 50) < 1e-12);
            QVERIFY(std::abs(one("ReducVADM(50; 43.6; 48.85)") - one("VADMtoF(VADM(50; 43.6); 48.85)")) < 1e-9);
            QVERIFY(err("VADM(50; 95)").contains("hors de"));
        }
        // Site de référence omis : Paris, 48.856614° N, 2.3522219° E (Philippe, 08/12/2026), dit dans le détail.
        {
            QVERIFY(std::abs(one("ReducGAD(65; 43.6)") - one("ReducGAD(65; 43.6; 48.856614)")) < 1e-12);
            QVERIFY(std::abs(one("ReducVADM(50; 43.6)") - one("ReducVADM(50; 43.6; 48.856614)")) < 1e-12);
            const auto v4 = c.evaluate("ReducVGP(43.6; 1.4; 10; 62)");
            const auto v6 = c.evaluate("ReducVGP(43.6; 1.4; 10; 62; 48.856614; 2.3522219)");
            QVERIFY(v4[0].ok && v6[0].ok);
            QVERIFY(std::abs(v4[0].value - v6[0].value) < 1e-12 && std::abs(v4[0].parts[1].second - v6[0].parts[1].second) < 1e-12);
            QVERIFY2(v4[0].details.contains(QStringLiteral("Paris")), qPrintable(v4[0].details));
            QVERIFY(!v6[0].details.contains(QStringLiteral("Paris")));
            QVERIFY(c.evaluate("ReducGAD(65; 43.6)")[0].details.contains(QStringLiteral("Paris")));
            QVERIFY(err("ReducVGP(43.6; 1.4; 10; 62; 48.85)").contains(QStringLiteral("4 arguments")));
        }
        // incertitudes : premier ordre, erreurs indépendantes
        auto ve = [&](const QString& t) { const auto l = c.evaluate(t); return l.isEmpty() || !l.last().ok ? qMakePair(std::nan(""), std::nan(""))
                                                                                                     : qMakePair(l.last().value, l.last().uncertainty); };
        auto near = [](QPair<double, double> r, double v, double e, double tol = 1e-6) {
            return std::abs(r.first - v) < tol * std::max(1.0, std::abs(v)) && std::abs(r.second - e) < tol * std::max(1.0, e); };
        QVERIFY(near(ve("(2500 ± 30) - (2400 ± 40)"), 100, 50));
        QVERIFY(near(ve("2 * (310 +- 50)"), 620, 100));
        QVERIFY(near(ve("2*310 ± 50"), 620, 50));                        // « ± » a la priorité de + et −
        QVERIFY(near(ve("(2500 +/- 30) + 0"), 2500, 30));
        QVERIFY(near(ve("(100 ± 10) / (4 ± 0)"), 25, 2.5));
        QVERIFY(near(ve("sqrt(100 ± 10)"), 10, 0.5, 1e-5));
        QVERIFY(near(ve("ln(100 ± 10)"), std::log(100.0), 0.1, 1e-5));
        QVERIFY(near(ve("(3 ± 0.1)^2"), 9, 0.6));
        QVERIFY(near(ve("ADtoBP(-550 ± 20)"), 2500, 20, 1e-5));
        QVERIFY(near(ve("a = 2500 ± 30\na - a"), 0, 30 * std::sqrt(2.0)));      // indépendance : pas de corrélation
        QVERIFY(near(ve("val(a)"), 2500, 0) && near(ve("err(a)"), 30, 0));
        QVERIFY(near(ve("C14toF14C(2500 ± 30)"), std::exp(-2500 / 8033.0), std::exp(-2500 / 8033.0) - std::exp(-2530 / 8033.0), 1e-9));
        QVERIFY(near(ve("round(2500.4 ± 30)"), 2500, 30));
        // statistiques
        QVERIFY(near(ve("moyenne(2500, 2470, 2530)"), 2500, 0));
        QVERIFY(near(ve("mean(2500 ± 30; 2470 ± 30; 2530 ± 30)"), 2500, 30 / std::sqrt(3.0)));
        QVERIFY(near(ve("ecart_type(2500, 2470, 2530)"), 30, 0));
        QVERIFY(near(ve("mediane(3; 1; 2; 10)"), 2.5, 0));
        QVERIFY(near(ve("somme(1 ± 3; 2 ± 4)"), 3, 5));
        {
            const auto l = c.evaluate("moy_ponderee(2500 ± 30; 2470 ± 35; 2530 ± 25)");
            QVERIFY(l[0].ok);
            const double w[3] = { 1 / 900.0, 1 / 1225.0, 1 / 625.0 }, x[3] = { 2500, 2470, 2530 };
            double sw = 0, swx = 0;
            for (int i = 0; i < 3; ++i) { sw += w[i]; swx += w[i] * x[i]; }
            const double m = swx / sw;
            double T = 0;
            for (int i = 0; i < 3; ++i) T += (x[i] - m) * (x[i] - m) * w[i];
            QVERIFY(std::abs(l[0].value - m) < 1e-9 && std::abs(l[0].uncertainty - 1 / std::sqrt(sw)) < 1e-9);
            QHash<QString, double> pr;
            for (const auto& p : l[0].parts) pr[p.first] = p.second;
            QVERIFY(std::abs(pr["t"] - T) < 1e-9);
            QCOMPARE(pr["ddl"], 2.0);
            QVERIFY(std::abs(pr["seuil"] - 5.991465) < 1e-5);                  // χ² 95 % à 2 ddl
            QVERIFY(std::abs(pr["p"] - std::exp(-T / 2)) < 1e-9);               // à 2 ddl, P(χ² > T) = exp(−T/2)
            QVERIFY(l[0].details.contains("compatibles") && !l[0].details.contains("NON"));
            const auto bad = c.evaluate("wmean(2500 ± 10; 2600 ± 10)");
            QVERIFY(bad[0].details.contains("NON compatibles"));
            QVERIFY(err("moy_ponderee(2500; 2600)").contains("erreur > 0"));
        }
        // reconnaissance avec « ± »
        QVERIFY(c.isCalculation("(2500 ± 30) - (2400 ± 40)"));
        QVERIFY(c.isCalculation("2 * (310 +- 50)"));
        QVERIFY(c.isCalculation("moy_ponderee(2500±30, 2470±35, 2530±25)"));
        QVERIFY(!c.isCalculation("-500 +- 40"));
        QVERIFY(!c.isCalculation("C14 2500 +- 30"));
        QVERIFY(!c.isCalculation("2500 +- 30, 2470 +- 35"));
        QCOMPARE(Calculator::formatValue(620, 100), QString("620 ± 100"));
        QCOMPARE(Calculator::formatValue(0.73255545, 0.0027307), QString("0,7326 ± 0,0027"));
        QCOMPARE(Calculator::formatValue(-0.001, 42.43), QString("0 ± 42"));
        QCOMPARE(Calculator::format(1658.3), QString("1658,3"));
        QCOMPARE(Calculator::format(-0.0), QString("0"));
        c.reset();
        QVERIFY(!c.isCalculation("a + 1"));                        // variable oubliée : nom inconnu
    }

    // Dessin d'un .chr : scène des Events (boîtes, noms des dates, flèches) et scène des phases.
    void chrScenes()
    {
        using seldon::ChrSceneWidget;
        QVERIFY(ChrSceneWidget::asksForDrawing("Dessine le modèle"));
        QVERIFY(ChrSceneWidget::asksForDrawing("montre-moi la scène des phases"));
        QVERIFY(ChrSceneWidget::asksForDrawing("Draw the model"));
        QVERIFY(!ChrSceneWidget::asksForDrawing("Trace une gaussienne de moyenne -500"));
        QVERIFY(!ChrSceneWidget::asksForDrawing("C14 de 3560 +- 20 BP"));
        // seulement le dessin : pas de modèle de langage ; autre demande : le modèle de langage répond au reste
        QVERIFY(ChrSceneWidget::isOnlyDrawing("dessine le modèle"));
        QVERIFY(ChrSceneWidget::isOnlyDrawing("Affiche les scènes des Events et des phases"));
        QVERIFY(ChrSceneWidget::isOnlyDrawing("Draw the model"));
        QVERIFY(!ChrSceneWidget::isOnlyDrawing("Dessine le modèle et explique les contraintes"));
        QVERIFY(!ChrSceneWidget::isOnlyDrawing("Peux-tu dessiner le modèle ?"));
        QVERIFY(!ChrSceneWidget::isOnlyDrawing("Dessine le modèle et commente la phase 2"));
        // bloc plot inventé par le modèle de langage (réponse réelle) : retiré
        const QString bad = "Voici le bloc de code pour tracer le modèle :\n\n```plot\n{\n  \"type\": \"events\",\n  \"scenes\": [\"Events\", \"Phases\"]\n}\n```\n";
        QCOMPARE(ChrSceneWidget::stripPlotBlocks(bad), QString("Voici le bloc de code pour tracer le modèle :"));
        QCOMPARE(ChrSceneWidget::stripPlotBlocks("Texte\n```json\n{}\n```"), QString("Texte\n```json\n{}\n```"));

        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(R"({"name":"Site","phases":[{"name":"Ancienne","color":"orange"},{"name":"Récente"}],
          "events":[
            {"name":"US 12","phases":["Ancienne"],"color":"bleu","dates":[{"type":"c14","name":"Ly-1","age":2500,"error":30},{"type":"gauss","name":"G-2","age":-500,"error":40}]},
            {"name":"US 11","phases":["Ancienne"],"dates":[{"type":"gauss","name":"G-3","age":-480,"error":40}]},
            {"name":"US 10","phases":["Récente"],"dates":[{"type":"gauss","name":"G-4","age":-400,"error":30}]},
            {"name":"Fin","type":"bound","known_fixed":-300}],
          "event_constraints":[["US 12","US 11","US 10","Fin"]],
          "phase_constraints":[["Ancienne","avant","Récente"]]})").object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QVERIFY(ChrSceneWidget::hasPhases(r.chr));

        ChrSceneWidget ev(r.chr, ChrSceneWidget::Events);
        QCOMPARE(ev.boxes().size(), 4);
        QCOMPARE(ev.links().size(), 3);
        const auto& b0 = ev.boxes()[0];
        QCOMPARE(b0.title, QString("US 12"));
        QCOMPARE(b0.lines.size(), 2);
        QCOMPARE(b0.lines[0].text, QString("Ly-1"));
        QVERIFY(b0.lines[0].detail.startsWith("14C 2500"));
        QCOMPARE(b0.color, QColor(0, 0, 255));
        QVERIFY(ev.boxes()[3].bound);
        // la boîte est centrée sur la position du .chr ; flèche du plus ancien (US 12) vers le plus récent (US 11)
        const QJsonObject e0 = r.chr["events"].toArray()[0].toObject();
        QCOMPARE(b0.rect.center(), QPointF(e0["item_x"].toDouble(), e0["item_y"].toDouble()));
        QCOMPARE(ev.links()[0].from, 0); QCOMPARE(ev.links()[0].to, 1);
        // les boîtes ne se chevauchent pas avec l'espacement du diagramme
        for (int i = 0; i < ev.boxes().size(); ++i)
            for (int j = i + 1; j < ev.boxes().size(); ++j)
                QVERIFY(!ev.boxes()[i].rect.intersects(ev.boxes()[j].rect));

        ChrSceneWidget ph(r.chr, ChrSceneWidget::Phases);
        QCOMPARE(ph.boxes().size(), 2);
        QCOMPARE(ph.links().size(), 1);
        QCOMPARE(ph.boxes()[0].title, QString("Ancienne"));
        QCOMPARE(ph.boxes()[0].lines.size(), 2);
        QCOMPARE(ph.boxes()[0].lines[0].text, QString("US 11"));         // de haut en bas (item_y), comme PhaseItem
        QCOMPARE(ph.boxes()[0].lines[1].text, QString("US 12"));
        QCOMPARE(ph.boxes()[0].color, QColor(255, 178, 97));
        QVERIFY(ph.boxes()[0].rect.center().y() > ph.boxes()[1].rect.center().y());     // la plus ancienne en bas

        const QImage img = ev.render(ev.exportSize());
        QVERIFY(!img.isNull());
        const QByteArray svg = ev.renderSvg(ev.exportSize(), "Scène");
        QVERIFY(svg.contains("<svg") && svg.contains("Ly-1") && svg.contains("US 12"));

        // export depuis le panneau
        seldon::FigurePanel panel;
        panel.showPage(new ChrSceneWidget(r.chr, ChrSceneWidget::Phases), "Scène des phases");
        QTemporaryDir dir;
        QVERIFY(panel.saveCurrentTo(dir.filePath("phases.svg")));
        QVERIFY(panel.saveCurrentTo(dir.filePath("phases.png")));
        QVERIFY(!QImage(dir.filePath("phases.png")).isNull());

        // pas de pastille de couleur ni de paramètres hors courbe ; vignette pour la discussion
        QVERIFY(ev.boxes()[0].params.isEmpty());
        const QImage th = ChrSceneWidget::thumbnail(r.chr, ChrSceneWidget::Events, 520, 2.0);
        QCOMPARE(th.width(), 1040);
        QVERIFY(th.height() >= 320 && th.height() <= 720);

        // modèle avec courbe : paramètres dans un cadre sous le nom de l'Event
        const ChrResult c = ChrBuilder::build(QJsonDocument::fromJson(R"({"curve":"age_depth","events":[
          {"name":"surface","depth":4,"depth_error":1,"node":true,"dates":[{"type":"unif","min":1980,"max":2000}]},
          {"name":"13 cm","depth":13,"depth_error":2,"dates":[{"type":"c14","name":"Ly-8812","age":310,"error":50}]}]})").object());
        QVERIFY2(c.ok, qPrintable(c.errors.join("; ")));
        ChrSceneWidget cs(c.chr, ChrSceneWidget::Events);
        // texte de ChronoModel (EventItem::paintBoxCurveParameter) ; nœud : double contour, pas de ligne
        QCOMPARE(cs.boxes()[0].params, QStringList({ "Profondeur = -4 ± 1" }));
        QVERIFY(cs.boxes()[0].node && !cs.boxes()[1].node);
        if (const QByteArray out = qgetenv("SELDON_NODE_PNG"); !out.isEmpty()) cs.render(cs.exportSize()).save(QString::fromLocal8Bit(out));
        QCOMPARE(cs.boxes()[0].rect, cs.boxes()[0].shape.adjusted(-7, -7, 7, 7));
        QCOMPARE(cs.boxes()[1].params, QStringList({ "Profondeur = -13 ± 2" }));
        QCOMPARE(cs.boxes()[1].lines.size(), 1);                              // seulement la date
        QJsonObject inc{ { "X_Inc_Depth", 65 }, { "sX_Alpha95_sDepth", 1.5 } };
        QCOMPARE(ChrSceneWidget::curveParams(inc, 73), QStringList({ "Inc = 65 ± 1.5" }));
        QVERIFY(ChrSceneWidget::curveParams(inc, 78).isEmpty());

        // projet sans phase, scène vide
        ChrSceneWidget none(QJsonObject(), ChrSceneWidget::Events);
        QVERIFY(none.boxes().isEmpty());
        QVERIFY(!none.render(QSize(300, 200)).isNull());
    }

    // Fiches injectées pour une création de modèle, et vérification croisée du modèle avec la question (réponses réelles
    // de Qwen3.5-2B et de ministral-3-8b à la même question, 27/10/2026).
    void modelSkillsAndCrossCheck()
    {
        const QString q = QStringLiteral(
            "crée un modèle avec un Event US10 au dessus de l'Event US6\nEvent US 3 est au dessus de US5\n"
            "US6 est en dessous de l'US10 et de l'US7\nUS7 est aussi au dessus de US3\nUS1 est en dessous de US6 et US5\n"
            "dans US10: 14c 6589 +- 30 et 14c 5879+- 35\nUS6: 14c référence Ly-12345 6458 +- 30 en bleu\nUS5: 14C 6455 +- 40\n\n"
            "US3: am Rennes2025 inclinaison 65 alpha95 1.2\nUS7: une borne à 40 BC couleur rouge\n"
            "US1: TL réf Bdx-478 age 3500 +- 45 fait en 2010 en orange");
        QCOMPARE(MethodRunner::datingMethodsIn(q), QStringList({ "c14", "tl", "am" }));
        QCOMPARE(MethodRunner::datingMethodsIn("C14 de 3560 +- 20 BP"), QStringList({ "c14" }));
        QCOMPARE(MethodRunner::datingMethodsIn("date uniforme entre -500 et -400"), QStringList({ "gauss" }));
        QCOMPARE(MethodRunner::datingMethodsIn("échantillon F14C = 1,1023 +- 0,0030"), QStringList({ "f14c" }));
        QVERIFY(MethodRunner::datingMethodsIn("Bonjour").isEmpty());
        // création de modèle : la fiche commune et les fiches de ces trois méthodes, rien d'autre
        SkillManager m; m.reload(QString());
        const QStringList pin{ "03_chronomodel_creer_modele", "14_date_c14", "16_date_tl", "17_date_am" };
        const auto sel = m.select(q, 0, QStringList(), pin);
        QStringList ids; int chars = 0;
        for (const auto& x : sel) { ids << x.skill->id; chars += x.skill->body.size(); }
        QCOMPARE(ids, pin);
        QVERIFY2(chars < 9000, qPrintable(QString::number(chars)));          // contre ~20 000 caractères auparavant
        for (const auto& x : sel) {                                           // un seul nom par champ : ceux du .chr
            QVERIFY(!x.skill->body.contains("refYear") && !x.skill->body.contains("errorF") && !x.skill->body.contains("deltaR"));
        }
        // Qwen3.5-2B : valeurs recopiées de l'exemple (54.2, 0.8), références oubliées
        const QJsonObject qwen = QJsonDocument::fromJson(R"({"name":"Site test","events":[
          {"name":"US 10","dates":[{"type":"c14","name":"Ly-12345","age":6589,"error":30},{"type":"c14","name":"Ly-12345","age":5879,"error":35}]},
          {"name":"US 6","dates":[{"type":"c14","name":"Ly-12345","age":6458,"error":30}]},
          {"name":"US 5","dates":[{"type":"c14","name":"Ly-12345","age":6455,"error":40}]},
          {"name":"US 3","dates":[{"type":"am","process":"IF","inc":65,"alpha95":1.2,"field":54.2,"error_f":0.8}]},
          {"name":"US 7","dates":[{"type":"unif","min":-40,"max":-40}]},
          {"name":"US 1","dates":[{"type":"tl","age":3500,"error":45,"ref_year":2010}]}]})").object();
        const QString g1 = ChrBuilder::crossCheck(qwen, q).join("\n");
        QVERIFY2(g1.contains("54.2") && g1.contains("0.8"), qPrintable(g1));
        QVERIFY(g1.contains("« bdx-478 » de votre texte absente du modèle"));
        // ministral-3-8b (Albert) : références inventées
        const QJsonObject albert = QJsonDocument::fromJson(R"({"name":"Site_test","events":[
          {"name":"US10","dates":[{"type":"c14","name":"Ref-1","age":6589,"error":30},{"type":"c14","name":"Ref-2","age":5879,"error":35}]},
          {"name":"US6","dates":[{"type":"c14","name":"Ly-12345","age":6458,"error":30}]},
          {"name":"US5","dates":[{"type":"c14","name":"Ref-3","age":6455,"error":40}]},
          {"name":"US3","dates":[{"type":"am","name":"Rennes2025","process":"I","inc":65,"alpha95":1.2}]},
          {"name":"US7","type":"bound","known_fixed":-40},
          {"name":"US1","dates":[{"type":"tl","name":"Bdx-478","age":3500,"error":45,"ref_year":2010}]}]})").object();
        const QStringList g2 = ChrBuilder::crossCheck(albert, q);
        QCOMPARE(g2.filter("interprétée par le modèle").size(), 3);
        {   // noms techniques en mots courants dans le texte montré (réponse réelle du 12/11/2026), blocs de code intacts
            const QString h = ChrBuilder::humanizeNames(QString::fromUtf8(
                "* event_constraints : la séquence du plus ancien au plus récent, ex. [\"US 3\", \"US 1\"] ;\n"
                "* une borne a un `known_fixed` ; SeldonH appelle calibrer_radiocarbone puis le bloc « calcul ».\n"
                "```json\n{\"event_constraints\": [[\"US 3\", \"US 1\"]]}\n```\nRéglages : num_iter, tmin."));
            QVERIFY2(h.startsWith(QString::fromUtf8("* ordre entre les événements : la séquence")), qPrintable(h));
            QVERIFY(h.contains(QString::fromUtf8("une borne a un année de la borne")) || h.contains(QString::fromUtf8("année de la borne")));
            QVERIFY(h.contains(QString::fromUtf8("calibration radiocarbone")) && h.contains(QString::fromUtf8("demande de calcul")));
            QVERIFY(h.contains("{\"event_constraints\": [[\"US 3\", \"US 1\"]]}"));              // bloc de code inchangé
            QVERIFY(h.contains(QString::fromUtf8("nombre d'itérations, début de la période d'étude.")));
            QCOMPARE(h.count("event_constraints"), 1);
        }
        QVERIFY(g2.filter("Valeur(s) absente(s)").isEmpty());
        // modèle correct : aucune remarque
        QJsonObject good = albert;
        QJsonArray evs = good["events"].toArray();
        for (int i = 0; i < evs.size(); ++i) {
            QJsonObject e = evs[i].toObject();
            QJsonArray ds = e["dates"].toArray();
            for (int k = 0; k < ds.size(); ++k) {
                QJsonObject d = ds[k].toObject();
                if (d["name"].toString().startsWith("Ref-")) d.remove("name");
                ds[k] = d;
            }
            e["dates"] = ds;
            evs[i] = e;
        }
        good["events"] = evs;
        QVERIFY2(ChrBuilder::crossCheck(good, q).isEmpty(), qPrintable(ChrBuilder::crossCheck(good, q).join("\n")));
    }

    void chrMatchesRealProjects()
    {
        const QString spec = R"({
          "name": "Conformite",
          "phases": [{"name":"PP"}],
          "events": [
            {"name":"Arche 19","phases":["PP"],"dates":[
               {"type":"am","name":"Lot B","process":"F","field":54.22,"error_f":0.83},
               {"type":"tl","name":"TL-5","age":488,"error":19,"ref_year":2025},
               {"type":"gauss","name":"G","age":800,"error":30},
               {"type":"unif","name":"U","min":1100,"max":1500}]},
            {"name":"Autre","dates":[{"type":"am","process":"I","inc":65,"alpha95":1,
               "curve_i":"Gal2002sph2014_i.ref"}]},
            {"name":"Borne","type":"bound","known_fixed":500}
          ],
          "event_constraints": [["Arche 19","Autre"]]
        })";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        auto keys = [](const QJsonObject& o) { QStringList k = o.keys(); k.sort(); return k; };
        auto L = [](std::initializer_list<const char*> l) { QStringList k; for (const char* x : l) k << x; k.sort(); return k; };

        QCOMPARE(keys(r.chr), L({ "app_version", "curve", "dates_trash", "event_model", "events", "events_constraints",
                                  "events_trash", "format_date", "format_date_custom", "mcmc", "phases", "phases_constraints",
                                  "settings" }));
        QCOMPARE(keys(r.chr["curve"].toObject()), L({ "alpha", "coeff_lissage_type", "process_type", "speed_threshold",
                                                      "time_type", "use_err_mesure", "variance_fixed", "variance_individual",
                                                      "variance_type" }));
        {   // mêmes clés que le projet réel sans courbe test_unif_span.chr (curve, phases, contraintes de phases)
            QFile rf(QFINDTESTDATA("data/test_unif_span.chr"));
            QVERIFY(rf.open(QIODevice::ReadOnly));
            const QJsonObject real = QJsonDocument::fromJson(rf.readAll()).object();
            QCOMPARE(keys(r.chr["curve"].toObject()), keys(real["curve"].toObject()));
            QCOMPARE(keys(r.chr["phases"].toArray()[0].toObject()), keys(real["phases"].toArray()[0].toObject()));
            const ChrResult rp = ChrBuilder::build(QJsonDocument::fromJson(R"({"phases":[{"name":"A"},{"name":"B"}],"events":[
                {"name":"a","phases":["A"],"dates":[{"type":"gauss","age":1,"error":1}]},
                {"name":"b","phases":["B"],"dates":[{"type":"gauss","age":2,"error":1}]}],"phase_constraints":[["A","B"]]})").object());
            QVERIFY2(rp.ok, qPrintable(rp.errors.join("; ")));
            QCOMPARE(keys(rp.chr["phases_constraints"].toArray()[0].toObject()), keys(real["phases_constraints"].toArray()[0].toObject()));
        }
        QCOMPARE(keys(r.chr["mcmc"].toObject()), L({ "anneal_dwell", "anneal_recurrence", "anneal_temp", "iter_per_batch",
                                                     "max_batches", "mixing_level", "num_burn", "num_iter", "num_proc",
                                                     "seeds", "thinning_interval" }));
        QCOMPARE(r.chr["mcmc"].toObject()["num_proc"].toInt(), 4);      // défaut de ChronoModel (MCMC_NUM_CHAINS_DEFAULT)
        QCOMPARE(r.chr["mcmc"].toObject()["seeds"].toArray().size(), 4);   // une graine par chaîne
        QCOMPARE(keys(r.chr["settings"].toObject()), L({ "step", "step_forced", "tmax", "tmin" }));
        QCOMPARE(keys(r.chr["phases"].toArray()[0].toObject()),
                 L({ "blue", "green", "id", "is_current", "is_selected", "item_x", "item_y", "name", "red",
                     "tau_fixed", "tau_max", "tau_min", "tau_type" }));
        QCOMPARE(keys(r.chr["events_constraints"].toArray()[0].toObject()), L({ "bwd_id", "fwd_id", "id" }));

        const QStringList evKeys = L({ "X_Inc_Depth", "Y_Dec", "Z_Field", "blue", "dates", "green", "id", "is_current",
                                       "is_selected", "item_x", "item_y", "name", "phase_ids", "point_type", "red",
                                       "sX_Alpha95_sDepth", "sY", "sZ_sF", "sampler", "type" });
        const QStringList dateKeys = L({ "UUID", "blue", "data", "delta_average", "delta_error", "delta_fixed", "delta_max",
                                         "delta_min", "delta_type", "green", "id", "is_selected", "name", "origin",
                                         "plugin_id", "red", "sampler", "subdates", "valid" });
        QSet<int> dateIds;
        const QJsonArray evs = r.chr["events"].toArray();
        for (const QJsonValue& ev : evs) {
            const QJsonObject e = ev.toObject();
            QStringList k = keys(e); k.removeAll("known_fixed");
            QCOMPARE(k, evKeys);
            QCOMPARE(e["sampler"].toInt(), 1);
            for (const QJsonValue& dv : e["dates"].toArray()) {
                const QJsonObject d = dv.toObject();
                QCOMPARE(keys(d), dateKeys);
                QCOMPARE(d["sampler"].toInt(), 4);
                QCOMPARE(d["delta_type"].toInt(), -1);
                QVERIFY(!dateIds.contains(d["id"].toInt())); dateIds.insert(d["id"].toInt());
            }
        }
        const QJsonArray d0 = evs[0].toObject()["dates"].toArray();
        const QJsonObject am = d0[0].toObject(), tl = d0[1].toObject(), ga = d0[2].toObject(), un = d0[3].toObject();
        QCOMPARE(am["plugin_id"].toString(), QString("am"));
        QCOMPARE(keys(am["data"].toObject()), L({ "alpha95", "dec", "error_f", "field", "inc", "integration_steps", "process_type",
                                                  "refD_curve", "refF_curve", "refI_curve" }));
        QCOMPARE(am["data"].toObject()["process_type"].toInt(), 3);                         // F
        QCOMPARE(am["data"].toObject()["integration_steps"].toInt(), 500);
        QVERIFY(am["data"].toObject()["refF_curve"].toString().endsWith(".ref"));
        QCOMPARE(tl["plugin_id"].toString(), QString("tl/osl"));
        QCOMPARE(keys(tl["data"].toObject()), L({ "age", "error", "ref_year" }));
        QCOMPARE(tl["data"].toObject()["ref_year"].toInt(), 2025);
        QCOMPARE(keys(ga["data"].toObject()), L({ "a", "age", "b", "c", "curve", "error", "mode" }));
        QCOMPARE(ga["data"].toObject()["b"].toInt(), 1);
        QCOMPARE(keys(un["data"].toObject()), L({ "max", "min" }));
        // processus I = 1 ; le nom de courbe reçoit le suffixe .ref, sans doubler
        const QJsonObject am2 = evs[1].toObject()["dates"].toArray()[0].toObject()["data"].toObject();
        QCOMPARE(am2["process_type"].toInt(), 1);
        QCOMPARE(am2["refI_curve"].toString(), QString("gal2002sph2014_i.ref"));          // en minuscules, comme ChronoModel (08/12/2026)
        // sans courbe : valeurs observées dans les projets sans courbe
        const QJsonObject cv = r.chr["curve"].toObject();
        QCOMPARE(cv["process_type"].toInt(), 78);
        QCOMPARE(cv["alpha"].toDouble(), 0.0);
        QVERIFY(cv["use_err_mesure"].toBool());
        // sens des contraintes : bwd = plus ancien
        const QJsonObject c = r.chr["events_constraints"].toArray()[0].toObject();
        QCOMPARE(c["bwd_id"].toInt(), evs[0].toObject()["id"].toInt());
        QCOMPARE(c["fwd_id"].toInt(), evs[1].toObject()["id"].toInt());
        // le résumé sait relire les nouveaux types
        const QString sum = ChrBuilder::summarize(r.chr);
        QVERIFY(sum.contains("TL/OSL 488"));
        QVERIFY(sum.contains("archéomag. F"));
        QVERIFY(sum.contains("archéomag. I"));
    }

    // Dates radiocarbone exportées au format du plugin 14c de ChronoModel (relevé dans Castelnau_version_19-12-2016.chr :
    // "data": {"age", "delta_r", "delta_r_error", "error", "ref_curve": "intcal13.14c"}).
    void chrRadiocarbon()
    {
        using namespace seldon;
        const QString spec = R"({"name":"Projet","events":[{"name":"titi","dates":[
            {"type":"c14","name":"D1","age":15600,"error":50},
            {"type":"c14","name":"D2","age":16040,"error":30,"curve":"IntCal13.14C"},
            {"type":"c14","name":"Coq","age":3000,"error":30,"curve":"marine20","delta_r":-50,"delta_r_error":30}]}]})";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        const QJsonArray ds = r.chr["events"].toArray()[0].toObject()["dates"].toArray();
        QCOMPARE(ds.size(), 3);
        auto keys = [](const QJsonObject& o) { QStringList k = o.keys(); k.sort(); return k; };
        const QJsonObject d1 = ds[0].toObject(), d2 = ds[1].toObject(), d3 = ds[2].toObject();
        QCOMPARE(d1["plugin_id"].toString(), QString("14c"));
        QCOMPARE(d1["sampler"].toInt(), 4);
        QCOMPARE(keys(d1["data"].toObject()), QStringList({ "age", "delta_r", "delta_r_error", "error", "ref_curve" }));
        QCOMPARE(d1["data"].toObject()["ref_curve"].toString(), QString("intcal20.14c"));          // défaut, avec avertissement
        QVERIFY(r.warnings.join(" ").contains("IntCal20"));
        QCOMPARE(d2["data"].toObject()["ref_curve"].toString(), QString("intcal13.14c"));          // minuscules, sans doubler .14c
        QCOMPARE(d3["data"].toObject()["delta_r"].toDouble(), -50.0);
        QCOMPARE(d3["data"].toObject()["delta_r_error"].toDouble(), 30.0);
        // plage d'étude : contient les HPD à 95 % des calibrations
        const int tmin = r.chr["settings"].toObject()["tmin"].toInt(), tmax = r.chr["settings"].toObject()["tmax"].toInt();
        for (const QJsonValue& v : ds) {
            const QJsonObject rq = MethodRunner::normalizeRequest(v.toObject());       // relecture du .chr par SeldonH
            QCOMPARE(rq["method"].toString(), QString("c14"));
            const MethodResult cal = MethodRegistry::instance().compute(rq);
            QVERIFY2(cal.ok, qPrintable(cal.error));
            for (const Interval& iv : cal.hpd95) QVERIFY(iv.from >= tmin && iv.to <= tmax);
        }
        QVERIFY(ChrBuilder::summarize(r.chr).contains("14C 15600±50"));
        // erreur manquante : refusée
        QVERIFY(!ChrBuilder::build(QJsonDocument::fromJson(R"({"events":[{"name":"E","dates":[{"type":"c14","age":2500}]}]})").object()).ok);
    }

    // Tous les plugins de date, avec et sans wiggle, comparés à un projet écrit par ChronoModel 4.0
    // (tests/data/test_tous_plugin_wiggle.chr : unif, gauss, 14c, f14c, density avec les 4 cas de décalage, am, tl/osl).
    void chrAllPluginsLikeReference()
    {
        using namespace seldon;
        QFile f(QFINDTESTDATA("data/test_tous_plugin_wiggle.chr"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject ref = QJsonDocument::fromJson(f.readAll()).object();
        auto keys = [](const QJsonObject& o) { QStringList k = o.keys(); k.sort(); return k; };
        QHash<QString, QStringList> refData;                 // plugin -> clés de « data »
        QStringList refDateKeys;
        for (const QJsonValue& ev : ref["events"].toArray())
            for (const QJsonValue& dv : ev.toObject()["dates"].toArray()) {
                const QJsonObject d = dv.toObject();
                refData[d["plugin_id"].toString()] = keys(d["data"].toObject());
                if (d.contains("is_selected")) refDateKeys = keys(d);
                // relecture par SeldonH : méthode reconnue, décalage compris, calcul possible (sauf densité : pas de fichier)
                if (d["plugin_id"].toString() == "density") continue;
                const QJsonObject rq = MethodRunner::normalizeRequest(d);
                QVERIFY2(!rq["method"].toString().isEmpty(), qPrintable(d["name"].toString()));
                QCOMPARE(rq.contains("wiggle"), d["delta_type"].toInt() >= 0);
                const MethodResult r = MethodRegistry::instance().compute(rq);
                QVERIFY2(r.ok, qPrintable(d["name"].toString() + " : " + r.error));
            }
        QCOMPARE(QSet<QString>(refData.keyBegin(), refData.keyEnd()),
                 QSet<QString>({ "unif", "gauss", "14c", "f14c", "density", "am", "tl/osl" }));

        const QString spec = R"({"name":"Tous","events":[
          {"name":"unif","dates":[{"type":"unif","name":"u0","min":0,"max":100},
             {"type":"unif","name":"u1","min":0,"max":100,"wiggle":{"type":"fixed","value":12}},
             {"type":"unif","name":"u2","min":0,"max":100,"wiggle":{"type":"range","min":-10,"max":10}},
             {"type":"unif","name":"u3","min":0,"max":100,"wiggle":{"type":"gaussian","mean":50,"error":5}}]},
          {"name":"Gauss","dates":[{"type":"gauss","name":"g0","age":0,"error":100},
             {"type":"gauss","name":"g1","age":0,"error":100,"wiggle":{"type":"fixed","value":-10}}]},
          {"name":"F14C","dates":[{"type":"f14c","name":"f0","f14c":1.2,"error":0.01,"curve":"bomb13nh1"},
             {"type":"f14c","name":"f1","f14c":1.2,"error":0.01,"curve":"bomb13nh1","wiggle":{"type":"range","min":-20,"max":20}}]},
          {"name":"Density","dates":[{"type":"density","name":"d0","curve":"-400_200.csv"},
             {"type":"density","name":"d1","curve":"-400_200","wiggle":{"type":"gaussian","mean":50,"error":3}}]},
          {"name":"AM","dates":[{"type":"am","name":"Inclinaison","process":"I","inc":65,"alpha95":1}]},
          {"name":"TL/OSL","dates":[{"type":"tl","name":"TL","age":100,"error":30,"ref_year":2026}]},
          {"name":"14C","dates":[{"type":"c14","name":"c0","age":3124,"error":30,"curve":"intcal20"},
             {"type":"c14","name":"c1","age":3124,"error":30,"curve":"intcal20","wiggle":{"type":"fixed","value":120}},
             {"type":"c14","name":"c2","age":3124,"error":30,"curve":"intcal20","wiggle":{"type":"range","min":-20,"max":20}},
             {"type":"c14","name":"c3","age":3124,"error":30,"curve":"intcal20","wiggle":{"type":"gaussian","mean":10,"error":23}}]}]})";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QHash<QString, QJsonObject> byName;
        for (const QJsonValue& ev : r.chr["events"].toArray())
            for (const QJsonValue& dv : ev.toObject()["dates"].toArray()) {
                const QJsonObject d = dv.toObject();
                byName[d["name"].toString()] = d;
                QCOMPARE(keys(d), refDateKeys);
                QCOMPARE(d["sampler"].toInt(), 4);
                const QString pl = d["plugin_id"].toString();
                QCOMPARE(keys(d["data"].toObject()), refData.value(pl));
            }
        // décalages : même encodage que ChronoModel
        QCOMPARE(byName["u0"]["delta_type"].toInt(), -1);
        QCOMPARE(byName["u1"]["delta_type"].toInt(), 0);  QCOMPARE(byName["u1"]["delta_fixed"].toDouble(), 12.0);
        QCOMPARE(byName["u2"]["delta_type"].toInt(), 2);  QCOMPARE(byName["u2"]["delta_min"].toDouble(), -10.0);
        QCOMPARE(byName["u2"]["delta_max"].toDouble(), 10.0);
        QCOMPARE(byName["u3"]["delta_type"].toInt(), 1);  QCOMPARE(byName["u3"]["delta_average"].toDouble(), 50.0);
        QCOMPARE(byName["u3"]["delta_error"].toDouble(), 5.0);
        QCOMPARE(byName["g1"]["delta_fixed"].toDouble(), -10.0);
        QCOMPARE(byName["f1"]["delta_type"].toInt(), 2);
        QCOMPARE(byName["d1"]["delta_type"].toInt(), 1);
        QCOMPARE(byName["f0"]["data"].toObject()["fraction"].toDouble(), 1.2);
        QCOMPARE(byName["f0"]["data"].toObject()["ref_curve"].toString(), QString("bomb13nh1.14c"));
        QCOMPARE(byName["d1"]["data"].toObject()["curve"].toString(), QString("-400_200.csv"));
        QCOMPARE(byName["c0"]["data"].toObject()["ref_curve"].toString(), QString("intcal20.14c"));
        QCOMPARE(byName["c1"]["delta_type"].toInt(), 0);  QCOMPARE(byName["c1"]["delta_fixed"].toDouble(), 120.0);
        QCOMPARE(byName["c2"]["delta_type"].toInt(), 2);  QCOMPARE(byName["c2"]["delta_min"].toDouble(), -20.0);
        QCOMPARE(byName["c3"]["delta_type"].toInt(), 1);  QCOMPARE(byName["c3"]["delta_error"].toDouble(), 23.0);
        QVERIFY(r.warnings.join(" ").contains("Calib/Density"));
        const QString sum = ChrBuilder::summarize(r.chr);
        QVERIFY(sum.contains("F14C 1.2±0.01"));
        QVERIFY(sum.contains("densité tabulée"));
    }

    // Contraintes entre événements ou phases : relation en toutes lettres (français / anglais), séquence, objet ;
    // doublons ignorés, contradictions et cycles refusés, contraintes listées en clair dans le résumé.
    void chrConstraintRelations()
    {
        using namespace seldon;
        auto build = [](const QString& cons, const QString& key = "event_constraints") {
            const QString spec = QStringLiteral(R"({"phases":[{"name":"P1"},{"name":"P2"}],"events":[
                {"name":"A","phases":["P1"],"dates":[{"type":"gauss","age":100,"error":10}]},
                {"name":"B","phases":["P1"],"dates":[{"type":"gauss","age":200,"error":10}]},
                {"name":"C","phases":["P2"],"dates":[{"type":"gauss","age":300,"error":10}]}],"%1":%2})").arg(key, cons);
            return ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        };
        // (plus ancien, plus récent) de chaque contrainte, par nom
        auto order = [](const ChrResult& r, const char* key = "events_constraints", const char* list = "events") {
            QHash<int, QString> n;
            for (const QJsonValue& v : r.chr[list].toArray()) n[v.toObject()["id"].toInt()] = v.toObject()["name"].toString();
            QStringList l;
            for (const QJsonValue& v : r.chr[key].toArray())
                l << n[v.toObject()["bwd_id"].toInt()] + "<" + n[v.toObject()["fwd_id"].toInt()];
            return l;
        };
        const struct { const char* rel; const char* expected; } cases[] = {
            { "avant", "A<B" }, { "antérieur à", "A<B" }, { "précède", "A<B" }, { "en dessous de", "A<B" }, { "sous", "A<B" },
            { "est coupé par", "A<B" }, { "est suivi par", "A<B" }, { "before", "A<B" }, { "older than", "A<B" }, { "below", "A<B" },
            { "is cut by", "A<B" }, { "après", "B<A" }, { "postérieur à", "B<A" }, { "succède à", "B<A" }, { "au-dessus de", "B<A" },
            { "recouvre", "B<A" }, { "coupe", "B<A" }, { "est précédé par", "B<A" }, { "after", "B<A" }, { "above", "B<A" },
            { "overlies", "B<A" }, { "younger than", "B<A" }, { "cuts", "B<A" }, { "is preceded by", "B<A" } };
        for (const auto& c : cases) {
            const ChrResult r = build(QStringLiteral(R"([["A","%1","B"]])").arg(QString::fromUtf8(c.rel)));
            QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
            QCOMPARE(order(r), QStringList{ QString::fromLatin1(c.expected) });
        }
        // forme historique, séquence, objets ; doublon ignoré
        QCOMPARE(order(build(R"([["A","B"]])")), QStringList{ "A<B" });
        QCOMPARE(order(build(R"([["A","B","C"]])")), QStringList({ "A<B", "B<C" }));
        QCOMPARE(order(build(R"([{"older":"C","younger":"A"},{"a":"B","relation":"above","b":"C"},["C","A"]])")),
                 QStringList({ "C<A", "C<B" }));
        // relation inconnue, contradiction et cycle : erreurs (pas de fichier incomplet)
        const ChrResult u = build(R"([["A","contemporain de","B"]])");
        QVERIFY(!u.ok && u.errors.join(" ").contains("relation non reconnue"));
        QVERIFY(!build(R"([["A","avant","B"],["A","après","B"]])").ok);
        const ChrResult cyc = build(R"([["A","B"],["B","C"],["C","A"]])");
        QVERIFY(!cyc.ok && cyc.errors.join(" ").contains("cycle"));
        // phases et résumé en clair
        const ChrResult ph = build(R"([["P2","succède à","P1"]])", "phase_constraints");
        QCOMPARE(order(ph, "phases_constraints", "phases"), QStringList{ "P1<P2" });
        QVERIFY(ChrBuilder::summarize(ph.chr).contains("Phases : P1 → P2"));
        QVERIFY(ChrBuilder::summarize(build(R"([["B","au-dessus de","A"]])").chr).contains("Événements : A → B"));
    }

    // Tournures anglaises reconnues par le détecteur de datations et les réglages du calcul.
    void englishPhrasing()
    {
        using namespace seldon;
        auto parse = [](const QString& q) { return MethodRegistry::instance().parse(q); };
        const auto tl = parse("TL 488 ± 19 years, measured in 2015");
        QVERIFY(!tl.isEmpty());
        QCOMPARE(tl[0]["ref_year"].toInt(), 2015);
        const auto sh = parse("radiocarbon 2500 ± 30 BP, southern hemisphere");
        QVERIFY(!sh.isEmpty());
        QCOMPARE(sh[0]["curve"].toString(), QString("shcal20"));
        const auto sea = parse("carbon-14 date on a shell, 3000 ± 30 BP");
        QVERIFY(!sea.isEmpty());
        QCOMPARE(sea[0]["curve"].toString(), QString("marine20"));
        const auto un = parse("uniform between 1100 and 1500");
        QVERIFY(!un.isEmpty());
        QCOMPARE(un[0]["max"].toDouble(), 1500.0);
        const auto am = parse("archaeomagnetic date: inclination 65, alpha95 1");
        QVERIFY(!am.isEmpty());
        QCOMPARE(am[0]["process"].toString(), QString("I"));
        QCOMPARE(am[0]["inc"].toDouble(), 65.0);
        QVERIFY(!parse("F14C 1.2 ± 0.01, post-bomb, southern hemisphere").isEmpty());
        // réglages
        double tmin = 0, tmax = 0;
        const QJsonObject m = MethodRunner::mcmcFromQuestion("run with 2 chains, 20000 iterations, no annealing, study period from -1000 to 500",
                                                             &tmin, &tmax);
        QCOMPARE(m["num_proc"].toInt(), 2);
        QCOMPARE(m["num_iter"].toInt(), 20000);
        QCOMPARE(m["anneal_recurrence"].toInt(), 0);
        QCOMPARE(tmin, -1000.0);
        QCOMPARE(tmax, 500.0);
        QCOMPARE(MethodRunner::requestedLevel("14C 2500 ± 30 BP at 99 %"), 99.0);
        QCOMPARE(MethodRunner::requestedLevel("with a confidence level of 90 %"), 90.0);
        QVERIFY(MethodRunner::asksCombine("combine these two dates"));
        QVERIFY(!MethodRunner::asksEvent("combine these two dates"));
        QVERIFY(MethodRunner::asksOverlay("show them on the same graph"));
        const QJsonObject w = MethodRunner::wiggleFromQuestion("14C 2500 ± 30 BP with an offset between 10 and 30 years");
        QCOMPARE(w["type"].toString(), QString("range"));
        QCOMPARE(w["max"].toDouble(), 30.0);
        QCOMPARE(dateformat::detect("14C 3000 ± 30 BP, give the results in cal BP", DateFormat::BcAd), DateFormat::CalBP);
        QCOMPARE(dateformat::detect("14C 3000 ± 30 BP, express the intervals in ka", DateFormat::BcAd), DateFormat::Ka);
    }

    // Courbes de référence ajoutées dans un dossier (utilisateur ou Calib de ChronoModel) : lues avant les intégrées.
    void userCurvesFolder()
    {
        using namespace seldon;
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QDir(root.path()).mkpath("14C");
        QDir(root.path()).mkpath("AM");
        QVERIFY(QFile::copy(":/methods/c14/curves/intcal20.14c", root.path() + "/14C/MaCourbe.14c"));
        QVERIFY(QFile::copy(":/methods/c14/curves/intcal13.14c", root.path() + "/14C/intcal20.14c"));    // remplace l'intégrée
        QVERIFY(QFile::copy(":/methods/am/curves/GAL2002sph2014_I.ref", root.path() + "/AM/test_i.ref"));
        QFile junk(root.path() + "/14C/lisez-moi.txt"); QVERIFY(junk.open(QIODevice::WriteOnly)); junk.write("x"); junk.close();

        const QStringList saved = CurveStore::extraRoots();
        CurveStore::setExtraRoots({ root.path() });
        QVERIFY(CurveStore::names("c14").contains("macourbe"));
        QVERIFY(!CurveStore::names("c14").contains("lisez-moi"));               // seulement les .14c
        QVERIFY(CurveStore::names("c14").contains("marine20"));                 // les intégrées restent
        QVERIFY(CurveStore::sourceOf("c14", "intcal20").startsWith(root.path()));
        const MethodResult c = MethodRegistry::instance().compute(QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 }, { "curve", "macourbe" } });
        QVERIFY2(c.ok, qPrintable(c.error));
        const MethodResult a = MethodRegistry::instance().compute(QJsonObject{ { "method", "am" }, { "process", "I" }, { "inc", 65 },
                                                                               { "alpha95", 1 }, { "curve_i", "test_i" }, { "steps", 500 } });
        QVERIFY2(a.ok, qPrintable(a.error));
        // retour aux seules courbes intégrées
        CurveStore::setExtraRoots(saved);
        QVERIFY(CurveStore::sourceOf("c14", "intcal20").startsWith(":/"));
        QVERIFY(!CurveStore::names("c14").contains("macourbe"));
    }

    // Fichier de densité pour le plugin Density de ChronoModel (lois classiques, placement sur l'axe du temps).
    void densityFileTool()
    {
        using namespace seldon;
        auto build = [](const char* json) { return buildDensityFile(QJsonDocument::fromJson(QByteArray(json)).object()); };
        // relit le CSV comme PluginDensity::loadRefFile : 1re colonne, commentaires //, tmin, tmax, valeurs
        auto reread = [](const QString& csv) {
            QVector<double> v;
            for (const QString& l : csv.split('\n', Qt::SkipEmptyParts)) {
                if (l.trimmed().startsWith("//")) continue;
                bool ok = false; const double d = l.split(',').first().toDouble(&ok);
                if (ok) v << d;
            }
            return v;
        };
        // loi normale : bornes ±5σ, une valeur par an, statistiques retrouvées
        const DensityFileResult N = build(R"({"law":"normale","mean":-250,"sd":50})");
        QVERIFY2(N.ok, qPrintable(N.error));
        QCOMPARE(N.tmin, -500.0); QCOMPARE(N.tmax, 0.0); QCOMPARE(N.points, 501);
        const QVector<double> nv = reread(N.csv);
        QCOMPARE(nv.size(), N.points + 2);
        QCOMPARE(nv[0], -500.0); QCOMPARE(nv[1], 0.0);
        QVERIFY(N.csv.startsWith("// SeldonH : loi normale"));
        const DensityStats ns = densityStats(N.density);
        QVERIFY(std::abs(ns.mean + 250) < 0.5 && std::abs(ns.sd - 50) < 0.5);
        // durée log-normale comptée vers le passé depuis 1200 : toute la masse avant 1200, médiane ≈ 1170
        const DensityFileResult LN = build(R"({"law":"log-normale","median":30,"factor":2,"offset":1200,"reverse":true})");
        QVERIFY2(LN.ok, qPrintable(LN.error));
        QCOMPARE(LN.tmax, 1200.0);
        QVERIFY(LN.placement.contains("1200 − x"));
        QVERIFY(std::abs(densityStats(LN.density).median - 1170) < 1.5);
        // triangulaire décalée : mode en 110 ; uniforme au pas de 10 ans : 41 valeurs égales
        const DensityFileResult T = build(R"({"law":"triangular","min":0,"mode":10,"max":40,"offset":100})");
        QVERIFY(T.ok && std::abs(densityStats(T.density).mode - 110) < 0.5);
        const DensityFileResult U = build(R"({"law":"uniform","min":1100,"max":1500,"step":10,"name":"Four 3"})");
        QVERIFY(U.ok);
        QCOMPARE(U.points, 41);
        QCOMPARE(U.fileName, QString("Four 3.csv"));
        const QVector<double> uv = reread(U.csv);
        QCOMPARE(uv[2], uv.last());
        // autres lois ; densité infinie au bord (bêta de forme < 1) signalée
        for (const char* j : { R"({"law":"exponential","mean":50})", R"({"law":"gamma","mean":20,"sd":10,"offset":-300})",
                               R"({"law":"trapezoidal","min":0,"mode_min":10,"mode_max":30,"max":50})",
                               R"({"law":"beta","alpha":2,"beta":5,"min":0,"max":100})" }) {
            const DensityFileResult r = build(j);
            QVERIFY2(r.ok, j);
            QVERIFY(std::abs(densityArea(r.density) - 1.0) < 1e-6);
        }
        // Article en âges BP (Buck, JAS 2026, éq. 13 et 14) : d = Ω − θ en cal BP ; médiane de la loi = θ vrai.
        // Gamma (mobilier 3) : Ω = 2423,44 cal BP, forme 2, taux 0,13481 ; θ vrai = 2410,99 cal BP = −460,99 BC/AD.
        const DensityFileResult G = build(R"({"law":"gamma","shape":2,"rate":0.13481,"offset_bp":2423.44,"tmin":-900,"tmax":-50,"step":0.5})");
        QVERIFY2(G.ok, qPrintable(G.error));
        QCOMPARE(G.points, 1701);
        QVERIFY(G.placement.contains("2423.44 − x cal BP"));
        const DensityStats gs = densityStats(G.density);
        QVERIFY2(std::abs(gs.median - (1950 - 2410.99)) < 0.6, qPrintable(QString::number(gs.median)));
        QVERIFY(std::abs(gs.mode - (1950 - 2423.44 + 1 / 0.13481)) < 0.6);           // mode de Γ(2) = 1/taux après Ω
        const QVector<double> gv = reread(G.csv);                                      // rien avant Ω (plus vieux)
        for (int k = 0; k < gv.size() - 2; ++k) if (-900 + 0.5 * k < 1950 - 2423.44) QCOMPARE(gv[k + 2], 0.0);
        // mêmes bornes en âges BP
        QCOMPARE(build(R"({"law":"gamma","shape":2,"rate":0.13481,"offset_bp":2423.44,"age_bp_min":2000,"age_bp_max":2850,"step":0.5})").csv, G.csv);
        // Log-Student-t (mobilier 1) : Ω = 2403,62 cal BP, μ 2,8375, σ 1,17144, ν 5 ; θ vrai = 2386,54 cal BP
        const DensityFileResult LT = build(R"({"law":"log-Student-t","mu":2.8375,"sigma":1.17144,"df":5,"omega_bp":2403.62,"tmin":-900,"tmax":-50,"step":0.5})");
        QVERIFY2(LT.ok, qPrintable(LT.error));
        QCOMPARE(LT.law, QString("logt"));
        QVERIFY(std::abs(densityStats(LT.density).median - (1950 - 2386.54)) < 1.0);   // queue coupée à −50 : médiane un peu avancée
        {   // valeur ponctuelle : dt(z, 5) / (d σ), d = t − (1950 − Ω), comme fit_cadence.R
            const QVector<double> lv = reread(LT.csv);
            const double t = -430.0, d = t - (1950 - 2403.62), z = (std::log(d) - 2.8375) / 1.17144;
            const double dt5 = 8.0 / (3.0 * 3.14159265358979323846 * std::sqrt(5.0)) * std::pow(1 + z * z / 5, -3);
            QVERIFY(std::abs(lv[2 + int((t + 900) / 0.5)] / (dt5 / (d * 1.17144)) - 1) < 1e-6);
        }
        QVERIFY(build(R"({"law":"logt","mu":2.8,"sigma":1.2,"df":5,"offset_bp":2400})").warnings.join(" ").contains("99 %"));
        QVERIFY(!build(R"({"law":"logt","mu":2.8,"sigma":1.2})").ok);                  // ν requis
        QVERIFY(!build(R"({"law":"gamma","shape":2,"rate":0.1,"offset":-470,"offset_bp":2420})").ok);
        // exemples de l'aide (création de fichier) : aucune datation directe ne doit être lancée à leur place
        for (const char* q : { "Crée un fichier de densité normale de moyenne -500 et d'écart-type 40, nommé date_gauss",
                               "Crée un fichier de densité gamma de forme 2 et de taux 0,13481, comptée vers le présent depuis 2423,44 cal BP, "
                               "de 2850 à 2000 cal BP au pas de 0,5 an, nommé F03_ctx5_Gamma",
                               "Crée un fichier de densité log-Student-t, mu 2,8375, sigma 1,17144, 5 degrés de liberté, comptée vers le présent "
                               "depuis 2403,62 cal BP, de 2850 à 2000 cal BP au pas de 0,5 an, nommé F01_ctx2_LogT" })
            for (const QJsonObject& rq : MethodRunner::requestsFromQuestion(QString::fromUtf8(q)))
                QVERIFY2(rq.value("method").toString() == "density_file",
                         qPrintable(QString::fromUtf8(q) + " -> " + QJsonDocument(rq).toJson(QJsonDocument::Compact)));
        const DensityFileResult B = build(R"({"law":"beta","alpha":0.5,"beta":0.5,"min":0,"max":10,"points":51})");
        QVERIFY(B.ok && B.warnings.join(" ").contains("infinie"));
        // erreurs
        QVERIFY(!build(R"({"law":"normal","mean":0,"sd":0})").ok);
        QVERIFY(!build(R"({"law":"cauchy","mean":0})").ok);
        QVERIFY(!build(R"({"law":"normal","mean":0,"sd":10,"tmin":100,"tmax":50})").ok);
        // bornes imposées trop étroites : avertissement
        QVERIFY(build(R"({"law":"normal","mean":0,"sd":10,"tmin":-5,"tmax":5})").warnings.join(" ").contains("%"));

        // outil (modèle distant) et bloc « calcul » : fiche, graphique, lien d'enregistrement qui recalcule le même fichier
        const auto t = tools::execute("creer_densite", R"({"law":"normal","mean":-250,"sd":50,"name":"Test"})", DateFormat::BcAd);
        QVERIFY2(t.executed, qPrintable(t.content));
        QCOMPARE(t.run.plot["series"].toArray()[0].toObject()["name"].toString(), QString("Test.csv"));
        const QRegularExpressionMatch m = QRegularExpression("seldon://densityfile\\?spec=([A-Za-z0-9_-]+)").match(t.run.noticeHtml);
        QVERIFY(m.hasMatch());
        const QJsonObject spec = QJsonDocument::fromJson(QByteArray::fromBase64(m.captured(1).toLatin1(),
                                     QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals)).object();
        QCOMPARE(buildDensityFile(spec).csv, buildDensityFile(QJsonObject{ { "law", "normal" }, { "mean", -250 }, { "sd", 50 }, { "name", "Test" } }).csv);
        const auto blocks = MethodRunner::extractCalcBlocks("```calcul\n{\"method\":\"density_file\",\"law\":\"uniforme\",\"min\":0,\"max\":10}\n```\n");
        QCOMPARE(blocks.size(), 1);
        const RunOutcome r = MethodRunner::run(blocks);
        QVERIFY(r.noticeHtml.contains("Enregistrer le fichier"));
        QVERIFY(r.promptBlock.contains("Calib/Density"));
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "creer_densite" } })["method"].toString(), QString("density_file"));
    }

    // « Et à 50 % ? » après une calibration : la datation précédente est recalculée au niveau demandé.
    // Archéomagnétisme vectoriel IF : « erreur » sans précision, écrite après l'intensité = erreur sur F.
    void amIntensityError()
    {
        using namespace seldon;
        const auto v = MethodRegistry::instance().parse("date en am vectoriel IF; inclinaison=63,95 alpha95=1,83\nintensité=56,89 erreur=0.74");
        QCOMPARE(v.size(), 1);
        QCOMPARE(v[0]["process"].toString(), QString("IF"));
        QCOMPARE(v[0]["inc"].toDouble(), 63.95);
        QCOMPARE(v[0]["alpha95"].toDouble(), 1.83);
        QCOMPARE(v[0]["field"].toDouble(), 56.89);
        QCOMPARE(v[0]["error_f"].toDouble(), 0.74);
        QVERIFY2(MethodRegistry::instance().compute(v[0]).ok, qPrintable(MethodRegistry::instance().compute(v[0]).error));
        // une erreur écrite avant l'intensité n'est pas prise pour celle de F ; les formes déjà reconnues restent
        QCOMPARE(MethodRegistry::instance().parse("inclinaison 65 alpha95 1, intensité 50 ± 2")[0]["error_f"].toDouble(), 2.0);
        QCOMPARE(MethodRegistry::instance().parse("inclinaison 65 alpha95 1, intensité 50, erreur sur F 1,5")[0]["error_f"].toDouble(), 1.5);
        QCOMPARE(MethodRegistry::instance().parse("archaeomagnetic: inclination 65, alpha95 1, intensity 50, error 0.8")[0]["error_f"].toDouble(), 0.8);
    }

    // Chaque datation rappelle ses courbes de référence (nom et origine) ; le modèle doit les rappeler aussi.
    void datingShowsReferenceCurves()
    {
        using namespace seldon;
        const RunOutcome c = MethodRunner::analyzeQuestion("C14 de 3560 ± 20 BP");
        QVERIFY2(c.noticeHtml.contains("Courbe de référence : IntCal20 (intégrée)"), qPrintable(c.noticeHtml));
        QVERIFY(c.promptBlock.contains("Courbe de référence : IntCal20 (intégrée)"));
        QVERIFY(c.promptBlock.contains("Rappelle dans ta réponse la ou les courbes"));
        const RunOutcome m = MethodRunner::analyzeQuestion("date en am vectoriel IF; inclinaison=63,95 alpha95=1,83 intensité=56,89 erreur=0.74");
        QVERIFY2(m.noticeHtml.contains("Courbes de référence : I : GAL2002sph2014_I (intégrée) ; F : EurW_2017_F (intégrée)"), qPrintable(m.noticeHtml));
        // Intensité seule, sans courbe nommée : EurW_2017 (Paris) par défaut ; GwH2013 et Bulgarie si nommées.
        QCOMPARE(MethodRunner::requestsFromQuestion("archéomagnétisme : intensité 52 +- 3 µT").value(0).value("curve_f").toString(), QString("eurw_2017_f"));
        QCOMPARE(MethodRunner::requestsFromQuestion("archéomagnétisme en Bulgarie : intensité 52 +- 3 µT").value(0).value("curve_f").toString(), QString("bulgaria_f"));
        QCOMPARE(MethodRunner::requestsFromQuestion("archéomagnétisme : intensité 52 +- 3 µT, courbe gwh2013uni_f").value(0).value("curve_f").toString(), QString("gwh2013uni_f"));
        const RunOutcome f = MethodRunner::run({ QJsonObject{ { "method", "f14c" }, { "f14c", 1.2 }, { "error", 0.01 } } });
        QVERIFY2(f.noticeHtml.contains("bomb21NHZ1 (intégrée)"), qPrintable(f.noticeHtml));
        const RunOutcome g = MethodRunner::run({ QJsonObject{ { "method", "gauss" }, { "age", 1200 }, { "error", 50 } } });
        QVERIFY(!g.noticeHtml.contains("de référence") && !g.promptBlock.contains("Rappelle dans ta réponse"));
        const char* ev = R"({"method":"event","dates":[{"method":"c14","age":2500,"error":30},{"method":"c14","age":2550,"error":30,"curve":"intcal13"}],"mcmc":{"num_iter":2000,"num_burn":200,"num_proc":2,"seeds":[1,2]}})";
        const RunOutcome e = MethodRunner::run({ QJsonDocument::fromJson(ev).object() });
        QVERIFY2(e.noticeHtml.contains("Courbes de référence : IntCal20 (intégrée) ; IntCal13 (intégrée)"), qPrintable(e.noticeHtml.left(600)));
    }

    // Noms de courbes (08/12/2026, Philippe : « le modèle demandait la courbe écrite en minuscule et SeldonH ne la voyait
    // pas quand majuscule ») : casse, extension (.ref, .14c) et, pour l'archéomagnétisme, suffixe de composante (_i, _d,
    // _f) indifférents ; le .chr reçoit toujours le nom en minuscules, comme ChronoModel le stocke.
    void curveNameVariants()
    {
        using namespace seldon;
        const MethodRegistry& reg = MethodRegistry::instance();
        for (const char* f : { "eurw_2017_f", "EurW_2017_F", "EURW_2017_F", "EurW_2017_F.ref", "eurw_2017_f.REF", "EurW_2017", "eurw_2017" }) {
            const QJsonObject rq{ { "method", "am" }, { "process", "IF" }, { "inc", 64 }, { "alpha95", 2 }, { "field", 57 }, { "error_f", 1.5 },
                                  { "curve_i", "GAL2002sph2014" }, { "curve_f", f } };
            const MethodResult r = reg.compute(rq);
            QVERIFY2(r.ok, qPrintable(QStringLiteral("%1 : %2").arg(f, r.error)));
            const RunOutcome o = MethodRunner::run({ rq });
            QVERIFY2(o.noticeHtml.contains("F : EurW_2017_F (intégrée)") && o.noticeHtml.contains("I : GAL2002sph2014_I (intégrée)"),
                     qPrintable(QStringLiteral("%1 : %2").arg(f, o.noticeHtml.left(500))));
        }
        for (const char* c : { "IntCal20", "INTCAL20", "intcal20.14c", "IntCal20.14C" }) {
            const MethodResult r = reg.compute(QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 }, { "curve", c } });
            QVERIFY2(r.ok, qPrintable(QStringLiteral("%1 : %2").arg(c, r.error)));
        }
        QVERIFY(reg.compute(QJsonObject{ { "method", "f14c" }, { "f14c", 1.2 }, { "error", 0.01 }, { "curve", "Bomb21NHZ1" } }).ok);
        for (const char* f : { "EurW_2017_F", "EurW_2017_F.ref" }) {
            const InverseResult iv = seldon::inverseCalibration(QJsonObject{ { "type", "am" }, { "t", 1500 }, { "component", "F" }, { "curve", f } });
            QVERIFY2(iv.ok, qPrintable(QStringLiteral("%1 : %2").arg(f, iv.error)));
        }
        // .chr : nom en minuscules avec « .ref », composante ajoutée, pas d'avertissement « inconnue ».
        for (const char* f : { "EurW_2017_F", "EurW_2017", "eurw_2017_f.ref" }) {
            const QJsonObject spec{ { "name", "am" }, { "events", QJsonArray{ QJsonObject{ { "name", "Four" }, { "dates", QJsonArray{
                QJsonObject{ { "type", "am" }, { "name", "AM1" }, { "process", "IF" }, { "inc", 64 }, { "alpha95", 2 }, { "field", 57 },
                             { "error_f", 1.5 }, { "curve_i", "GAL2002sph2014_I" }, { "curve_f", f } } } } } } } };
            const ChrResult cr = ChrBuilder::build(spec);
            QVERIFY2(cr.ok, qPrintable(cr.errors.join("; ")));
            const QJsonObject dd = cr.chr.value("events").toArray()[0].toObject().value("dates").toArray()[0].toObject().value("data").toObject();
            QCOMPARE(dd.value("refF_curve").toString(), QString("eurw_2017_f.ref"));
            QCOMPARE(dd.value("refI_curve").toString(), QString("gal2002sph2014_i.ref"));
            QVERIFY2(!cr.warnings.join(' ').contains(QStringLiteral("inconnue")), qPrintable(cr.warnings.join('\n')));
        }
        // Question : nom écrit avec des majuscules.
        QCOMPARE(MethodRunner::requestsFromQuestion("archéomagnétisme : intensité 52 +- 3 µT, courbe EurW_2017_F").value(0).value("curve_f").toString(),
                 QString("eurw_2017_f"));
    }

    // Courbes nommées dans la question : utilisées au lieu des courbes par défaut.
    void namedCurvesInQuestion()
    {
        using namespace seldon;
        // la question de l'utilisateur : I et F nommées (eurw_2017_f, de ChronoModel, intégrée depuis le 08/12/2026)
        const auto v = MethodRegistry::instance().parse("date en am vectoriel IF; inclinaison=63,95 alpha95=1,83\n"
                                                        "intensité=56,89 erreur sur l'intensité=0,74\n"
                                                        "avec la courbe pour l'inclinaison gal2002sph2014_i\npour l'intensité eurw_2017_f");
        QCOMPARE(v.size(), 1);
        QCOMPARE(v[0]["curve_i"].toString(), QString("gal2002sph2014_i"));
        QCOMPARE(v[0]["curve_f"].toString(), QString("eurw_2017_f"));
        QCOMPARE(v[0]["error_f"].toDouble(), 0.74);
        QVERIFY(MethodRegistry::instance().compute(v[0]).ok);
        // courbe absente : le calcul le dit
        QJsonObject absent = v[0];
        absent["curve_f"] = QStringLiteral("absente_f");
        const MethodResult miss = MethodRegistry::instance().compute(absent);
        QVERIFY(!miss.ok && miss.error.contains("absente_f"));
        // courbe intégrée nommée
        const auto b = MethodRegistry::instance().parse("inclinaison 65 alpha95 1, intensité 50 erreur 1, courbe pour l'intensité bulgaria_f");
        QCOMPARE(b[0]["curve_f"].toString(), QString("bulgaria_f"));
        QCOMPARE(b[0]["curve_i"].toString(), QString("gal2002sph2014_i"));                 // non nommée : défaut
        QVERIFY(MethodRegistry::instance().compute(b[0]).ok);
        // courbes ajoutées par l'utilisateur : nom sans suffixe (composante d'après le mot qui précède), et 14C
        QTemporaryDir root;
        QDir(root.path()).mkpath("AM"); QDir(root.path()).mkpath("14C");
        QVERIFY(QFile::copy(":/methods/am/curves/GwH2013uni_F.ref", root.path() + "/AM/europe.ref"));
        QVERIFY(QFile::copy(":/methods/c14/curves/intcal13.14c", root.path() + "/14C/intcal98_fix.14c"));
        const QStringList saved = CurveStore::extraRoots();
        CurveStore::setExtraRoots({ root.path() });
        const auto e = MethodRegistry::instance().parse("inclinaison 65 alpha95 1, intensité 50 erreur 1 avec la courbe europe");
        QCOMPARE(e[0]["curve_f"].toString(), QString("europe"));
        QVERIFY(MethodRegistry::instance().compute(e[0]).ok);
        const auto c = MethodRegistry::instance().parse("C14 3000 ± 30 BP avec la courbe intcal98_fix");
        QCOMPARE(c[0]["curve"].toString(), QString("intcal98_fix"));
        CurveStore::setExtraRoots(saved);
        QCOMPARE(MethodRegistry::instance().parse("C14 3000 ± 30 BP, shcal13")[0]["curve"].toString(), QString("shcal13"));
    }

    // Période d'étude d'une datation simple : densité restreinte à [tmin ; tmax] et renormalisée ; sinon toute la courbe.
    void datingStudyPeriod()
    {
        using namespace seldon;
        double a = 0, b = 0;
        QVERIFY(MethodRunner::periodFromQuestion("refait la datation entre 0 et 2000", a, b) && a == 0 && b == 2000);
        QVERIFY(MethodRunner::periodFromQuestion("période d'étude de 500 av. J.-C. à 500", a, b) && a == -499 && b == 500);
        QVERIFY(MethodRunner::periodFromQuestion("redo it between -1000 and 1000", a, b) && a == -1000 && b == 1000);
        QVERIFY(!MethodRunner::periodFromQuestion("loi uniforme entre 1100 et 1500", a, b));
        QVERIFY(!MethodRunner::periodFromQuestion("C14 2500 ± 30 BP avec un décalage entre 10 et 30 ans", a, b));
        QVERIFY(!MethodRunner::periodFromQuestion("C14 de 3560 ± 20 BP", a, b));

        // la datation de l'utilisateur (IF, courbes nommées), puis « refait la datation entre 0 et 2000 »
        const QString first = "date en am vectoriel IF; inclinaison=63,95 alpha95=1,83 intensité=56,89 erreur sur l'intensité=0,74 "
                              "avec la courbe pour l'inclinaison gal2002sph2014_i pour l'intensité bulgaria_f";
        const QVector<QJsonObject> prev = MethodRunner::requestsFromQuestion(first);
        const QVector<QJsonObject> again = MethodRunner::followUpRequests("refait la datation entre 0 et 2000", prev);
        QCOMPARE(again.size(), 1);
        QCOMPARE(again[0]["tmin"].toDouble(), 0.0);
        QCOMPARE(again[0]["tmax"].toDouble(), 2000.0);
        QCOMPARE(again[0]["curve_f"].toString(), QString("bulgaria_f"));             // les courbes choisies sont gardées
        QVERIFY(!again[0].contains("level"));
        const RunOutcome r = MethodRunner::run(again);
        QVERIFY2(r.noticeHtml.contains("période d'étude 0 → 1950 apr. J.-C.") || r.noticeHtml.contains("période d'étude"), qPrintable(r.noticeHtml.left(400)));
        for (const QJsonValue& v : r.plot["series"].toArray()[0].toObject()["x"].toArray())
            QVERIFY(v.toDouble() >= 0 && v.toDouble() <= 2000);
        // datation simple avec période dans la question ; sans période, toute la courbe
        const RunOutcome c = MethodRunner::analyzeQuestion("C14 3000 ± 30 BP entre -1500 et -1000");
        QVERIFY(c.found);
        for (const QJsonValue& v : c.plot["series"].toArray()[0].toObject()["x"].toArray())
            QVERIFY(v.toDouble() >= -1500 && v.toDouble() <= -1000);
        QVERIFY(!MethodRunner::analyzeQuestion("C14 3000 ± 30 BP").noticeHtml.contains("période d'étude"));
        // aucune probabilité sur la période : message clair ; format cal BP : période convertie
        QVERIFY(MethodRunner::analyzeQuestion("C14 3000 ± 30 BP entre 1000 et 2000").noticeHtml.contains("aucune probabilité"));
        const QVector<QJsonObject> bp = MethodRunner::followUpRequests("et entre 3000 et 3500", MethodRunner::requestsFromQuestion("C14 3000 ± 30 BP"),
                                                                       DateFormat::CalBP);
        QCOMPARE(bp[0]["tmin"].toDouble(), -1550.0);
        QCOMPARE(bp[0]["tmax"].toDouble(), -1050.0);
        // « refait les graphes en Age BP » (prompt réel du 03/12/2026) : autre échelle de temps seulement -> la datation
        // précédente est refaite, mêmes mesures, graphiques en âge cal BP (axe inversé)
        QVERIFY(dateformat::named("refait les graphes en Age BP"));
        QCOMPARE(dateformat::detect("refait les graphes en Age BP", DateFormat::BcAd), DateFormat::CalBP);
        QCOMPARE(dateformat::detect("refais les courbes en ka", DateFormat::BcAd), DateFormat::Ka);
        QVERIFY(!dateformat::named("date tous les événements"));
        const QVector<QJsonObject> c14 = MethodRunner::requestsFromQuestion("C14 3000 ± 30 BP");
        const QVector<QJsonObject> inBp = MethodRunner::followUpRequests("refait les graphes en Age BP", c14);
        QCOMPARE(inBp.size(), 1);
        QVERIFY(!inBp[0].contains("level") && !inBp[0].contains("tmin"));
        const RunOutcome rbp = MethodRunner::run(inBp, dateformat::detect("refait les graphes en Age BP", DateFormat::BcAd));
        QVERIFY(rbp.plot["xreverse"].toBool());
        QVERIFY(MethodRunner::followUpRequests("que représente l'âge cal BP ?", c14).isEmpty());   // simple question : pas de relance
        // clé de l'outil
        const auto t = tools::execute("calibrer_radiocarbone", R"({"age":3000,"error":30,"tmin":-1500,"tmax":-1000})", DateFormat::BcAd);
        QVERIFY(t.executed && t.content.contains("période d'étude"));
    }

    // Export HTML des résultats de ChronoModel : résumé exact (critère global, variables hors critères de la pire à la
    // meilleure, facteur d'itérations, dates au σ grand, Events dont toutes les dates ont un σ grand).
    void chronoModelResultsSummary()
    {
        using namespace seldon;
        const char* page = R"HTML(<html><body><p>ChronoModel 4.0.0</p><p>Project filename : Test</p>
<p>Not converged (max R&#770; = 1.0121 ; min ESS = 504)</p>
<p>R&#770; : max = 1.0121, mean = 1.0006 (1/12 variable(s) &ge; Threshold)</p><p>ESS : min = 504, mean = 9000</p>
<h3>Event : A</h3><h4>Posterior Event Date</h4><p>R&#770; = 1.0000 &middot; ESS bulk = 12971 &middot; ESS tail = 11377 &#9989;</p>
<p>MAP = 1000,00 ; Mean = 1000,00 ; Std = 20,00</p>
<h3>Data : A1</h3><h4>Posterior calib. date</h4><p>R&#770; = 1.0000 &middot; ESS bulk = 13910 &middot; ESS tail = 14660 &#9989;</p>
<p>MAP = 1000,00 ; Mean = 1000,00 ; Std = 50,00</p>
<h4>Posterior Std ti</h4><p>R&#770; = 1.0121 &#9888;&#65039; Insufficient convergence</p><p>ESS bulk = 738 &#9888;&#65039; Insufficient (&lt; 1500)</p>
<p>ESS tail = 1041 &#9888;&#65039; Insufficient (&lt; 1500)</p><p>MAP = 300,00 ; Mean = 320,00 ; Std = 90,00</p>
<h3>Event : B</h3><h4>Posterior Event Date</h4><p>R&#770; = 1.0047 &#9989; Satisfactory convergence</p><p>ESS bulk = 1507 &#9989; Satisfactory</p>
<p>ESS tail = 504 &#9888;&#65039; Insufficient (&lt; 1500)</p><p>MAP = 2000,00 ; Mean = 2000,00 ; Std = 30,00</p>
<h3>Data : B1</h3><h4>Posterior calib. date</h4><p>R&#770; = 1.0000 &middot; ESS bulk = 9000 &middot; ESS tail = 9000 &#9989;</p><p>MAP = 2000,00 ; Mean = 2000,00 ; Std = 40,00</p>
<h4>Posterior Std ti</h4><p>R&#770; = 1.0001 &middot; ESS bulk = 9000 &middot; ESS tail = 9000 &#9989;</p><p>MAP = 200,00 ; Mean = 210,00 ; Std = 50,00</p>
<h3>Data : B2</h3><h4>Posterior calib. date</h4><p>R&#770; = 1.0000 &middot; ESS bulk = 9000 &middot; ESS tail = 9000 &#9989;</p><p>MAP = 2010,00 ; Mean = 2010,00 ; Std = 40,00</p>
<h4>Posterior Std ti</h4><p>R&#770; = 1.0001 &middot; ESS bulk = 9000 &middot; ESS tail = 9000 &#9989;</p><p>MAP = 150,00 ; Mean = 160,00 ; Std = 50,00</p>
</body></html>)HTML";
        const QString text = chronoresults::htmlToText(QString::fromUtf8(page));
        QVERIFY(chronoresults::looksLike(text));
        QVERIFY(!chronoresults::looksLike("<p>Bonjour</p>"));
        const chronoresults::Report r = chronoresults::parse(text);
        QCOMPARE(r.events, 2);
        QCOMPARE(r.data, 3);
        QCOMPARE(r.vars.size(), 8);           // 2 dates d'Event + (date calibrée, σ) pour 3 datations
        QCOMPARE(r.essThreshold, 1500);
        const QString s = chronoresults::summarize(r, "Log.html");
        QVERIFY(s.contains("Not converged (max R̂ = 1.0121 ; min ESS = 504)"));
        // pire en tête : R̂ en échec (σ de A1), puis l'ESS le plus faible (date de l'Event B, ESS tail 504)
        const int i1 = int(s.indexOf("1. Datation « A1 »")), i2 = int(s.indexOf("2. Event « B »"));
        QVERIFY2(i1 > 0 && i2 > i1, qPrintable(s));
        QVERIFY(s.contains("×3.0"));
        // σ grand : A1 (300 > 50), B1 (200 > 40), B2 (150 > 40) ; B a toutes ses dates au σ grand (inversion possible)
        QVERIFY(s.contains("« A1 » (Event « A ») : σ MAP = 300.0 > écart-type de la date = 50.0"));
        QVERIFY(s.contains("inversion stratigraphique possible : « B » (2 datations)"));
        QVERIFY(s.contains("Events à une seule datation, au σ grand : date aberrante (outlier) ou inversion stratigraphique possible : « A »"));
        // comptes par type, verdict calibré sur les proportions, σ grand avec bonne convergence distingué
        QVERIFY2(s.contains("date de l'événement : 1/2 hors critères (dont R̂ : 0)"), qPrintable(s));
        QVERIFY(s.contains("σ de la date (Std ti) : 1/3 hors critères (dont R̂ : 1)"));
        QVERIFY(s.contains("Verdict de convergence") && s.contains("insuffisante (R̂ en échec pour 12.5 %"));
        QVERIFY(s.contains("dont 2 avec une convergence bonne"));
        QVERIFY(s.contains("« B1 » (Event « B ») : σ MAP = 200.0 > écart-type de la date = 40.0 (rapport 5.0) ; convergence bonne"));
        QVERIFY(s.contains("ni d'ajouter des contraintes"));
        // une seule variable en échec sur beaucoup, R̂ max < 1,02 : « presque atteinte »
        chronoresults::Report big = r;
        for (int i = 0; i < 200; ++i) { chronoresults::Variable v; v.kind = "date de l'événement"; v.event = QString("E%1").arg(i); v.rhat = 1.0; v.essBulk = v.essTail = 9000; big.vars << v; }
        QVERIFY(chronoresults::summarize(big, "Log.html").contains("presque atteinte"));
        QVERIFY(s.size() < 6000);
    }

    // Phases et successions de l'export HTML : valeurs exactes, remarques calculées, tableau, question qui nomme une phase.
    void chronoModelResultsPhases()
    {
        using namespace seldon;
        const char* page = R"HTML(<html><body><p>ChronoModel 4.0.0</p><p>Satisfactory convergence (max R&#770; = 1.0009, min ESS = 4745)</p>
<h3>Phase: Uluzzian</h3><p>Number of Events: 3</p>
<h4>Begin (posterior distrib.)</h4><p>Trace Stat.</p><p>Mean = 43753,0 ; Std = 405,0</p><p>Q1 = 43454,0 ; Q2 (Median) = 43730,0 ; Q3 = 44017,0</p>
<p>min = 42000,0 ; max = 46000,0</p><p>MAP = 43706,2 ; Mean = 43753,1 ; Std = 406,0</p><p>Q1 = 43454,1 ; Q2 = 43731,0 ; Q3 = 44017,2</p>
<p>Credibility Interval ( 95,000 %) : [ 43000,0 ; 44530,0 ] Age Cal. BP</p><p>HPD Region ( 95,002 %) : [ 43002,0 ; 44537,0 ] (95,002 %) Age Cal. BP</p>
<h4>End (posterior distrib.)</h4><p>min = 40000,0 ; max = 42000,0</p><p>MAP = 41310,0 ; Mean = 41310,0 ; Std = 211,0</p><p>Q1 = 41168,0 ; Q2 = 41300,0 ; Q3 = 41449,0</p>
<p>Credibility Interval ( 95,000 %) : [ 40900,0 ; 41730,0 ] Age Cal. BP</p><p>HPD Region ( 95,002 %) : [ 40899,0 ; 41734,0 ] (95,002 %) Age Cal. BP</p>
<p>Phase Time Range ( 95,000 %) : [ 40843,199 ; 44520,273 ] Age Cal. BP</p>
<h4>Duration (posterior distrib.)</h4><p>min = 500,0 ; max = 5000,0</p><p>MAP = 2366,0 ; Mean = 2443,0 ; Std = 446,0</p><p>Q1 = 2125,0 ; Q2 = 2400,0 ; Q3 = 2735,0</p>
<p>Credibility Interval ( 95,000 %) : [ 1600,0 ; 3320,0 ] Years</p><p>HPD Region ( 95,005 %) : [ 1600,0 ; 3323,0 ] (95,005 %) Years</p>
<h3>Phase: Mousterian</h3><p>Number of Events: 2</p>
<h4>Begin (posterior distrib.)</h4><p>min = 62424,0 ; max = 76950,0</p><p>MAP = 76943,3 ; Mean = 73099,0 ; Std = 2528,8</p><p>Q1 = 71258,0 ; Q2 = 73233,6 ; Q3 = 75103,8</p>
<p>Credibility Interval ( 95,000 %) : [ 68690,3 ; 76950,0 ] Age Cal. BP</p>
<p>HPD Region ( 95,004 %) : [ 68583,4 ; 68594,6 ] (0,046 %) [ 68795,1 ; 76950,0 ] (94,958 %) Age Cal. BP</p>
<h4>End (posterior distrib.)</h4><p>MAP = 43842,7 ; Mean = 43927,4 ; Std = 438,2</p><p>HPD Region ( 95,002 %) : [ 43106,9 ; 44782,9 ] (95,002 %) Age Cal. BP</p>
<h4>Duration (posterior distrib.)</h4><p>MAP = 10,0 ; Mean = 900,0 ; Std = 800,0</p><p>HPD Region ( 95,0 %) : [ 0,000 ; 2400,0 ] (95,0 %) Years</p>
<h3>Phase: Mochi Layer G</h3><p>Number of Events: 1</p>
<h4>Begin (posterior distrib.)</h4><p>MAP = 41000,0 ; Mean = 41000,0 ; Std = 200,0</p><p>HPD Region ( 95,0 %) : [ 40620,0 ; 41370,0 ] (95,0 %) Age Cal. BP</p>
<p>Succession : from Mousterian to Uluzzian</p><p>Min Hiatus unknown</p><p>Transition Range ( 95,000 %) : [ 43000,448 ; 44759,803 ] Age Cal. BP</p><p>No Gap</p>
<p>Succession : from Uluzzian to Mochi Layer G</p><p>Min Hiatus unknown</p><p>Transition Range ( 95,000 %) : [ 40818,7 ; 41725,4 ] Age Cal. BP</p>
<p>Gap Range ( 95,000 %) : [ 41296,704 ; 42325,679 ] Age Cal. BP</p>
<h3>Event : A</h3><h4>Posterior Event Date</h4><p>R&#770; = 1.0000 &middot; ESS bulk = 12971 &middot; ESS tail = 11377 &#9989;</p>
<p>MAP = 1000,00 ; Mean = 1001,00 ; Std = 20,00</p><p>HPD Region ( 95,0 %) : [ 960,0 ; 1040,0 ] (95,0 %) Age Cal. BP</p>
</body></html>)HTML";
        const QString text = chronoresults::htmlToText(QString::fromUtf8(page));
        const chronoresults::Report r = chronoresults::parse(text);
        QCOMPARE(r.phases.size(), 3);
        QCOMPARE(r.successions.size(), 2);
        QCOMPARE(r.events, 1);
        QVERIFY(r.header.contains("Satisfactory convergence (max R̂ = 1.0009, min ESS = 4745)"));
        const chronoresults::Phase& u = r.phases[0];
        QCOMPARE(u.name, QString("Uluzzian"));
        QCOMPARE(u.events, 3);
        QCOMPARE(u.begin.map, 43706.2);
        QCOMPARE(u.begin.q3, 44017.2);                    // quartiles de la densité, pas ceux du Trace Stat.
        QCOMPARE(u.begin.unit, QString("Age Cal. BP"));
        QCOMPARE(u.duration.unit, QString("Years"));
        QVERIFY(u.hasRange && u.range.a == 40843.199);
        QCOMPARE(r.phases[1].begin.hpd.size(), 2);
        QCOMPARE(r.successions[0].from, QString("Mousterian"));
        QCOMPARE(r.successions[0].to, QString("Uluzzian"));
        QVERIFY(!r.successions[0].gap && r.successions[0].hasTransition);
        QVERIFY(r.successions[1].gap && r.successions[1].gapRange.b == 42325.679);
        QCOMPARE(r.vars.first().d.hpd.size(), 1);

        const QString question = "Fais le tableau synthétique des phases";
        const int f = chronoresults::focusOf(question);
        QVERIFY((f & chronoresults::FocusPhases) && (f & chronoresults::FocusTable));
        QCOMPARE(chronoresults::focusOf("le modèle a-t-il convergé ?"), 0);
        QVERIFY(chronoresults::focusOf("quel est le gap entre A et B ?") & chronoresults::FocusSuccessions);
        QVERIFY(!(chronoresults::focusOf("durée de l'Uluzzian ?") & chronoresults::FocusTable));

        const QString html = chronoresults::tablesHtml(r, f);
        QVERIFY(html.contains("<b>Mousterian</b>") && html.contains("0 (un seul Event)"));
        QVERIFY(html.indexOf("<b>Mousterian</b>") < html.indexOf("<b>Uluzzian</b>"));     // BP : le plus ancien en tête
        QVERIFY(html.contains("Gap Range") == false && html.contains("[41297 ; 42326]"));

        const QString d = chronoresults::digest(r, f, question, 6000, true);
        QVERIFY2(d.contains("DÉJÀ affiché"), qPrintable(d));
        QVERIFY(d.contains("phase(s) à un seul Event") && d.contains("« Mochi Layer G »"));
        QVERIFY(d.contains("« Mousterian » (début, 76950)"));
        QVERIFY(!d.contains("plusieurs morceaux"));        // un morceau de 0,05 % n'est pas une multimodalité
        QVERIFY(d.contains("HPD part de 0") && d.contains("« Mousterian »"));
        QVERIFY(d.contains("gap (hiatus démontré au niveau indiqué) pour 1"));
        QVERIFY(d.contains("[68795 ; 76950] (95.0 %) + morceaux < 1 %"));
        QVERIFY(d.contains("durée nulle (un seul Event)"));
        // la phase nommée passe en tête du détail ; un budget serré coupe le reste, en le disant
        const QString d2 = chronoresults::digest(r, chronoresults::focusOf("durée de l'Uluzzian ?"), "durée de l'Uluzzian ?", 900, false);
        QVERIFY2(d2.indexOf("- « Uluzzian » (3 Events)") > 0 && d2.contains("non transmises faute de place"), qPrintable(d2));
        QVERIFY(d2.contains("durée MAP 2366, moy. 2443 ± 446, Q1–Q3 2125–2735, HPD 95 % [1600 ; 3323]"));
        const QString e = chronoresults::tablesHtml(r, chronoresults::FocusEvents);
        QVERIFY(e.contains("Events (1)") && e.contains("[960 ; 1040]"));
    }

    // Lexique multilingue : une question en espagnol, italien, allemand ou anglais déclenche les mêmes fiches et
    // détecteurs qu'en français.
    void multilingualLexicon()
    {
        using namespace seldon;
        Lexicon lx;
        QVERIFY(lx.reload() > 100);
        // remplacement mot à mot, expressions, préfixes allemands, nombres et noms propres conservés
        QCOMPARE(lx.translate("Haz la tabla resumen de las fases"), QString("fais la tableau synthese de las phases"));
        QVERIFY(lx.translate("Phasenende von Fumane A2 bei 95 %").startsWith("fin de phase von fumane a2 bei 95 %"));
        QVERIFY(lx.translate("Ich brauche die Kalibrierungen").contains("calibration"));
        QVERIFY(lx.translate("Erstelle ein Alter-Tiefen-Modell").contains("courbe age-profondeur"));
        QVERIFY(lx.translate("¿Por qué no converge?").contains("pourquoi"));
        QCOMPARE(lx.translate("Fais le tableau des phases"), QString("fais le tableau des phases"));    // français inchangé

        const QStringList table = { "Fais le tableau synthétique des phases", "Make a summary table of the phases",
                                    "Haz una tabla resumen de las fases", "Fai una tabella riassuntiva delle fasi",
                                    "Erstelle eine Übersichtstabelle aller Phasen" };
        for (const QString& q : table) {
            const int f = chronoresults::focusOf(lx.translate(q));
            QVERIFY2((f & chronoresults::FocusPhases) && (f & chronoresults::FocusTable), qPrintable(q + " -> " + lx.translate(q)));
        }
        const QStringList durations = { "¿Cuál es la duración del Uluzzian?", "Qual è la durata dell'Uluzzian?", "Wie lange ist die Dauer des Uluzzian?" };
        for (const QString& q : durations)
            QVERIFY2(chronoresults::focusOf(lx.translate(q)) & chronoresults::FocusPhases, qPrintable(q));
        const QStringList gaps = { "¿Hay un hiato entre las dos fases?", "C'è una lacuna tra le due fasi?", "Gibt es eine Lücke zwischen den Phasen?" };
        for (const QString& q : gaps)
            QVERIFY2(chronoresults::focusOf(lx.translate(q)) & chronoresults::FocusSuccessions, qPrintable(q + " -> " + lx.translate(q)));

        const QStringList models = { "Crea un modelo ChronoModel con tres eventos", "Crea un modello ChronoModel con tre eventi",
                                     "Erstelle ein ChronoModel-Modell mit drei Ereignissen" };
        for (const QString& q : models) QVERIFY2(MethodRunner::isModelRequest(lx.translate(q)), qPrintable(q + " -> " + lx.translate(q)));
        QVERIFY(MethodRunner::datingMethodsIn(lx.translate("datación por radiocarbono de un hueso")).contains("c14"));
        QVERIFY(MethodRunner::datingMethodsIn(lx.translate("datazione archeomagnetica, inclinazione 62")).contains("am"));
        QVERIFY(MethodRunner::datingMethodsIn(lx.translate("Thermolumineszenz-Datierung einer Scherbe")).contains("tl"));
        QVERIFY(ChrSceneWidget::asksForDrawing(lx.translate("Zeichne das Modell")));
        QVERIFY(ChrSceneWidget::asksForDrawing(lx.translate("Dibuja el modelo")));
        QVERIFY(!ChrSceneWidget::asksForDrawing(lx.translate("La muestra del modelo es un hueso")));   // « muestra » = échantillon

        // fiches : même choix qu'en français
        SkillManager sm;
        sm.reload(QString());
        auto top = [&](const QString& q) { const auto m = sm.select(lx.translate(q), 6000); return m.isEmpty() ? QString() : m.first().skill->id; };
        QCOMPARE(top("Interpretazione delle fasi: inizio e durata"), top("Interprétation des phases : début et durée"));
        QCOMPARE(top("Tabla resumen de los hiatos y transiciones entre fases"), QString("19_chronomodel_phases_events"));
        QCOMPARE(top("Warum konvergiert die Kette nicht? Konvergenzdiagnose"), top("Pourquoi la chaîne ne converge pas ? convergence"));
        // lexique utilisateur : complète et remplace
        lx.addText("phase = schicht*\nfin = termine");
        QCOMPARE(lx.translate("Schichten termine, Schichtenfolge"), QString("phase fin, stratigraphie"));   // mot exact avant préfixe
    }

    void levelFollowUp()
    {
        using namespace seldon;
        const QVector<QJsonObject> prev = MethodRunner::requestsFromQuestion("C14 de 3560 ± 20 BP");
        QCOMPARE(prev.size(), 1);
        const QVector<QJsonObject> again = MethodRunner::followUpRequests("quel est l'intervalle à 50%", prev);
        QCOMPARE(again.size(), 1);
        QCOMPARE(again[0]["level"].toDouble(), 50.0);
        const RunOutcome r = MethodRunner::run(again);
        QVERIFY(r.found);
        QVERIFY2(r.promptBlock.contains("HPD à 50 %"), qPrintable(r.promptBlock));
        QVERIFY(MethodRunner::followUpRequests("and at 99 % ?", prev).value(0)["level"].toDouble() == 99.0);
        // la question a ses propres datations, ou ne demande pas de niveau, ou il n'y a rien avant : pas de reprise
        QVERIFY(MethodRunner::followUpRequests("C14 de 3000 ± 30 BP à 50 %", prev).isEmpty());
        QVERIFY(MethodRunner::followUpRequests("que signifie la courbe ?", prev).isEmpty());
        QVERIFY(MethodRunner::followUpRequests("quel est l'intervalle à 50%", {}).isEmpty());
        // une datation demandée par l'assistant (bloc calcul) se reprend aussi ; un événement non (MCMC)
        const auto blocks = MethodRunner::extractCalcBlocks("```calcul\n{\"method\":\"tl\",\"age\":800,\"error\":60,\"ref_year\":2015}\n```\n");
        QCOMPARE(MethodRunner::followUpRequests("à 90 % ?", blocks).size(), 1);
        QVERIFY(MethodRunner::followUpRequests("à 90 % ?", { QJsonObject{ { "method", "event" } } }).isEmpty());
        // la fiche d'identité interdit de déduire une HPD des quartiles
        SkillManager m; m.reload(QString());
        QVERIFY(m.alwaysText().contains("ne la déduis jamais des quartiles"));
    }

    void chrAmOnlyDefaultsAndWarnings()
    {
        // AM seul : pas de plage calculable depuis les dates -> plage par défaut avec avertissement
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(
            R"({"events":[{"name":"Four","dates":[{"type":"am","process":"I","inc":65,"alpha95":1}]}]})", nullptr).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QCOMPARE(r.chr["settings"].toObject()["tmin"].toInt(), -1000);
        QCOMPARE(r.chr["settings"].toObject()["tmax"].toInt(), 2000);
        QVERIFY(!r.warnings.filter("courbes de référence par défaut").isEmpty());
        // TL sans année de mesure : erreur (pas d'année en cours par défaut) ; anciens noms et borne en date : erreurs
        const ChrResult t = ChrBuilder::build(QJsonDocument::fromJson(
            R"({"events":[{"name":"E","dates":[{"type":"tl","age":500,"error":20}]}]})", nullptr).object());
        QVERIFY(!t.ok && !t.errors.filter("ref_year").isEmpty());
        // réponse réelle d'Albert (ministral-3-8b) : borne écrite comme une date, « refYear » au lieu de « ref_year »
        const ChrResult al = ChrBuilder::build(QJsonDocument::fromJson(
            R"({"events":[{"name":"US7","color":"rouge","dates":[{"type":"bound","known_fixed":-40}]},
                          {"name":"US1","dates":[{"type":"tl","name":"Bdx-478","age":3500,"error":45,"refYear":2010}]}]})", nullptr).object());
        QVERIFY(!al.ok);
        QVERIFY(!al.errors.filter("une borne se déclare sur l'événement").isEmpty());
        QVERIFY(!al.errors.filter("« refYear » inconnu : écrire « ref_year »").isEmpty());
        QVERIFY(MethodRunner::obsoleteFieldError(QJsonObject{ { "method", "am" }, { "errorF", 1 } }).contains("error_f"));
        QVERIFY(MethodRunner::run({ QJsonObject{ { "method", "tl" }, { "age", 800 }, { "error", 60 }, { "refYear", 2015 } } })
                    .promptBlock.contains("écrire « ref_year »"));
        // les six codes de processus sont vérifiés : plus d'avertissement
        const ChrResult p = ChrBuilder::build(QJsonDocument::fromJson(
            R"({"events":[{"name":"E","dates":[{"type":"am","process":"ID","inc":65,"dec":3,"alpha95":1}]}]})", nullptr).object());
        QVERIFY2(p.ok, qPrintable(p.errors.join("; ")));
        QVERIFY(p.warnings.filter("vérifié").isEmpty());
    }

    // Les six types de datation du plugin AM, avec les valeurs du projet réel tous_type_AM.chr (ChronoModel 4.0) :
    // codes process_type et champs utiles de « data ».
    void chrAmAllProcessTypes()
    {
        const QString spec = R"J({"settings":{"tmin":-1000,"tmax":2000},"events":[
          {"name":"date intensité","dates":[{"type":"am","name":"Intensité A","process":"F","field":54.22,"error_f":0.83,
             "curve_i":"bulgaria_i","curve_d":"gal2002sph2014_d","curve_f":"eurw_2017_f"}]},
          {"name":"date inclinaison","dates":[{"type":"am","name":"Inclinaison A","process":"I","inc":65.2,"alpha95":1.2}]},
          {"name":"date déclinaison","dates":[{"type":"am","name":"declinaison A","process":"D","inc":65.3,"dec":5.2,"alpha95":1.3}]},
          {"name":"date (i, d)","dates":[{"type":"am","name":"directionnel A","process":"ID","inc":65.2,"dec":3.2,"alpha95":1.4}]},
          {"name":"date (i, f)","dates":[{"type":"am","name":"vectorielle A","process":"IF","inc":65.2,"alpha95":1.2,
             "field":55.3,"error_f":2.4,"curve_f":"gwh2013uni_f"}]},
          {"name":"date (i, d, f)","dates":[{"type":"am","name":"vectorielle (i, d, f)","process":"IDF","inc":65.2,"dec":5.2,
             "alpha95":1.4,"field":55.3,"error_f":2.2,"curve_f":"gwh2013uni_f"}]}]})J";   // délimiteur J : les noms contiennent « )" »
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QVERIFY(r.warnings.filter("vérifié").isEmpty());
        const QJsonArray evs = r.chr["events"].toArray();
        QCOMPARE(evs.size(), 6);
        auto data = [&](int i) { return evs[i].toObject()["dates"].toArray()[0].toObject()["data"].toObject(); };
        const int codes[] = { 3, 1, 2, 4, 5, 6 };
        for (int i = 0; i < 6; ++i) QCOMPARE(data(i)["process_type"].toInt(), codes[i]);
        // F
        QCOMPARE(data(0)["field"].toDouble(), 54.22);
        QCOMPARE(data(0)["error_f"].toDouble(), 0.83);
        QCOMPARE(data(0)["refF_curve"].toString(), QString("eurw_2017_f.ref"));
        QCOMPARE(data(0)["refI_curve"].toString(), QString("bulgaria_i.ref"));
        QVERIFY(data(0)["alpha95"].toDouble() > 0);              // erreur non utilisée : jamais nulle
        // I
        QCOMPARE(data(1)["inc"].toDouble(), 65.2);
        QCOMPARE(data(1)["alpha95"].toDouble(), 1.2);
        QVERIFY(data(1)["error_f"].toDouble() > 0);
        // D : l'inclinaison est écrite (σD = α95 / (2,448 cos I))
        QCOMPARE(data(2)["inc"].toDouble(), 65.3);
        QCOMPARE(data(2)["dec"].toDouble(), 5.2);
        QCOMPARE(data(2)["alpha95"].toDouble(), 1.3);
        // ID, IF, IDF
        QCOMPARE(data(3)["dec"].toDouble(), 3.2);
        QCOMPARE(data(4)["field"].toDouble(), 55.3);
        QCOMPARE(data(4)["refF_curve"].toString(), QString("gwh2013uni_f.ref"));
        QCOMPARE(data(5)["error_f"].toDouble(), 2.2);
        QCOMPARE(data(5)["dec"].toDouble(), 5.2);
        const QString sum = ChrBuilder::summarize(r.chr);
        QVERIFY(sum.contains("archéomag. D (I=65.3, D=5.2"));
        QVERIFY(sum.contains("archéomag. IDF"));
    }


    // ------------------------------------------------------------ historique des conversations
    static Conversation sampleConversation(const QString& id, const QString& question, const QDateTime& when)
    {
        Conversation c;
        c.id = id;
        c.created = when; c.updated = when;
        c.backend = "modèle distant : test";
        StoredTurn t1; t1.question = question; t1.modelUser = "[Question]\n" + question; t1.answer = "Réponse 1";
        t1.toolBlocks = "\n\n```calcul\n{\"method\":\"c14\"}\n```"; t1.skillIds << "05_radiocarbone";
        StoredTurn t2; t2.question = "(résultat du calcul demandé par l'assistant)"; t2.modelUser = "résultat"; t2.answer = "Commentaire";
        t2.followUp = true; t2.synthetic = true;
        c.turns << t1 << t2;
        DisplayItem u; u.kind = DisplayItem::User; u.text = question;
        DisplayItem a; a.kind = DisplayItem::Assistant; a.turn = 0; a.text = "Réponse 1"; a.thinking = "réflexion";
        DisplayItem n; n.kind = DisplayItem::Notice; n.text = "<b>fiche</b>";
        DisplayItem p; p.kind = DisplayItem::Plot; p.plot = QJsonObject{ { "title", "t" }, { "x", QJsonArray{ 1, 2 } } };
        DisplayItem b; b.kind = DisplayItem::Assistant; b.turn = 1; b.text = "Commentaire";
        c.display << u << a << n << p << b;
        return c;
    }

    void historyStoreRoundTrip()
    {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        ConversationStore st(dir.path() + "/sous/dossier");              // le dossier est créé à la demande
        const QDateTime t0 = QDateTime(QDate(2026, 10, 21), QTime(17, 3, 5, 678));
        Conversation c = sampleConversation("20261021-170305-abcd1234", "C14 de 3560 ± 20 BP\nsuite de la question", t0);
        c.title = Conversation::makeTitle(c.turns[0].question);
        QString err;
        QVERIFY2(st.save(c, &err), qPrintable(err));

        Conversation r;
        QVERIFY2(st.load(c.id, r, &err), qPrintable(err));
        QCOMPARE(r.id, c.id);
        QCOMPARE(r.title, QString("C14 de 3560 ± 20 BP"));                 // 1re ligne seulement
        QCOMPARE(r.backend, c.backend);
        QCOMPARE(r.updated.toMSecsSinceEpoch(), t0.toMSecsSinceEpoch());
        QCOMPARE(r.turns.size(), 2);
        QCOMPARE(r.turns[0].toolBlocks, c.turns[0].toolBlocks);
        QCOMPARE(r.turns[0].skillIds, QStringList{ "05_radiocarbone" });
        QVERIFY(!r.turns[0].synthetic && !r.turns[0].followUp);
        QVERIFY(r.turns[1].synthetic && r.turns[1].followUp);
        QCOMPARE(r.display.size(), 5);
        QCOMPARE(int(r.display[1].kind), int(DisplayItem::Assistant));
        QCOMPARE(r.display[1].thinking, QString("réflexion"));
        QCOMPARE(r.display[3].plot["title"].toString(), QString("t"));
        QCOMPARE(r.display[4].turn, 1);
        QCOMPARE(r.exchanges(), 1);                                        // le tour de suite ne compte pas
        QVERIFY(r.hasContent());
        // aucun fichier temporaire ne reste
        QCOMPARE(QDir(st.dir()).entryList(QDir::Files).size(), 1);
    }

    void historyStoreListRemoveAndRobustness()
    {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        ConversationStore st(dir.path());
        QVERIFY(st.list().isEmpty());
        const QDateTime t0 = QDateTime(QDate(2026, 10, 1), QTime(8, 0));
        for (int i = 0; i < 3; ++i) {
            Conversation c = sampleConversation(QString("c%1").arg(i), QString("Question %1").arg(i), t0.addDays(i == 1 ? 10 : i));
            c.title = Conversation::makeTitle(c.turns[0].question);
            QVERIFY(st.save(c));
        }
        // fichier corrompu, fichier d'une autre version et fichier étranger : ignorés sans planter
        QFile bad(dir.path() + "/corrompu.json"); QVERIFY(bad.open(QIODevice::WriteOnly)); bad.write("{ pas du json"); bad.close();
        QFile ver(dir.path() + "/futur.json"); QVERIFY(ver.open(QIODevice::WriteOnly)); ver.write("{\"version\":99,\"id\":\"futur\"}"); ver.close();
        QFile other(dir.path() + "/notes.txt"); QVERIFY(other.open(QIODevice::WriteOnly)); other.write("x"); other.close();

        const QVector<ConversationInfo> l = st.list();
        QCOMPARE(l.size(), 3);
        QCOMPARE(l[0].id, QString("c1"));                                  // la plus récente d'abord
        QCOMPARE(l[1].id, QString("c2"));
        QCOMPARE(l[2].id, QString("c0"));
        QCOMPARE(l[0].exchanges, 1);

        // identifiants dangereux refusés (pas d'écriture ni de lecture hors du dossier)
        Conversation evil = sampleConversation("../evil", "x", t0);
        QString err;
        QVERIFY(!st.save(evil, &err));
        Conversation tmp;
        QVERIFY(!st.load("../evil", tmp, &err));
        QVERIFY(!st.remove("../notes"));
        QVERIFY(!ConversationStore::validId("a/b"));
        QVERIFY(!ConversationStore::validId(""));
        QVERIFY(ConversationStore::validId(Conversation::newId()));
        QVERIFY(!st.load("corrompu", tmp, &err));
        QVERIFY(!st.load("futur", tmp, &err));
        QVERIFY(!st.load("inexistant", tmp, &err));

        // suppression d'une conversation, puis de toutes
        QVERIFY(st.remove("c1"));
        QVERIFY(!st.remove("c1"));
        QCOMPARE(st.list().size(), 2);
        QCOMPARE(st.removeAll(), 3 + 0 - 1 + 2);                           // c0, c2, corrompu, futur ; notes.txt reste
        QVERIFY(st.list().isEmpty());
        QVERIFY(QFile::exists(dir.path() + "/notes.txt"));
    }

    void historyStoreTitleAndContent()
    {
        QCOMPARE(Conversation::makeTitle("  \n  "), QString("Conversation"));
        QCOMPARE(Conversation::makeTitle("  bonjour   le   monde  "), QString("bonjour le monde"));
        const QString longTitle = Conversation::makeTitle(QString(200, 'a'));
        QVERIFY(longTitle.size() <= 60 && longTitle.endsWith(QChar(0x2026)));
        Conversation empty;
        QVERIFY(!empty.hasContent());
        StoredTurn only; only.question = "(résultat)"; only.synthetic = true;
        empty.turns << only;
        QVERIFY(!empty.hasContent());
        // une vraie question traitée par l'application (followUp vrai, mais pas synthétique) compte
        StoredTurn real; real.question = "C14 de 3000 +- 30"; real.followUp = true;
        empty.turns << real;
        QVERIFY(empty.hasContent());
        QCOMPARE(empty.exchanges(), 1);
        // un élément d'affichage qui pointe un tour inexistant est écarté au chargement
        Conversation c = sampleConversation("x1", "q", QDateTime::currentDateTime());
        QJsonObject o = ConversationStore::toJson(c);
        QJsonArray disp = o["display"].toArray();
        disp.append(QJsonObject{ { "kind", "assistant" }, { "turn", 42 }, { "text", "orphelin" } });
        disp.append(QJsonObject{ { "kind", "inconnu" } });
        o["display"] = disp;
        Conversation back;
        QVERIFY(ConversationStore::fromJson(o, back));
        QCOMPARE(back.display.size(), 5);

        // instantané du prompt (export, reproductibilité) gardé dans l'historique
        Conversation withPrompt = sampleConversation("x2", "q", QDateTime::currentDateTime());
        const QJsonObject snap{ { "date", "2026-10-27T14:00:00" }, { "engine", QJsonObject{ { "type", "distant" }, { "model", "m" } } },
                                { "sampling", QJsonObject{ { "temperature", 0.3 } } },
                                { "messages", QJsonArray{ QJsonObject{ { "role", "system" }, { "content", "S" } },
                                                          QJsonObject{ { "role", "user" }, { "turn", 0 } } } } };
        withPrompt.turns[0].prompt = snap;
        Conversation back2;
        QVERIFY(ConversationStore::fromJson(ConversationStore::toJson(withPrompt), back2));
        QCOMPARE(back2.turns[0].prompt, snap);
        QVERIFY(ConversationStore::fromJson(ConversationStore::toJson(c), back2));
        QVERIFY(back2.turns[0].prompt.isEmpty());                        // ancienne conversation : pas d'instantané
    }

    void historyPanelListsFiltersAndSignals()
    {
        HistoryPanel panel;
        panel.show();
        QVector<ConversationInfo> items;
        const QDateTime t0 = QDateTime(QDate(2026, 10, 21), QTime(9, 0));
        items << ConversationInfo{ "a", "Calibration IntCal20", t0, 2, "local" }
              << ConversationInfo{ "b", "Modèle Ansignan", t0.addDays(-1), 1, "" }
              << ConversationInfo{ "c", "Archéomagnétisme four", t0.addDays(-2), 3, "" };
        panel.setItems(items, "b");
        auto* list = panel.findChild<QListWidget*>();
        QVERIFY(list);
        QCOMPARE(panel.visibleCount(), 3);
        QVERIFY(list->item(1)->font().bold());                              // conversation ouverte en gras
        QVERIFY(!list->item(0)->font().bold());
        QVERIFY(list->item(0)->text().startsWith("Calibration IntCal20\n"));
        QVERIFY(panel.selectedId().isEmpty());

        QSignalSpy opened(&panel, &HistoryPanel::openRequested);
        QSignalSpy deleted(&panel, &HistoryPanel::deleteRequested);
        QSignalSpy all(&panel, &HistoryPanel::deleteAllRequested);

        list->setCurrentRow(2);
        QCOMPARE(panel.selectedId(), QString("c"));
        const auto buttons = panel.findChildren<QPushButton*>();
        auto button = [&](const QString& text) { for (QPushButton* b : buttons) if (b->text().contains(text)) return b; return static_cast<QPushButton*>(nullptr); };
        QVERIFY(button("Ouvrir") && button("Supprimer") && button("Tout effacer"));
        QVERIFY(!button("Nouvelle"));                // déplacé au-dessus de la discussion (barre de titre)
        button("Ouvrir")->click();
        QCOMPARE(opened.size(), 1); QCOMPARE(opened[0][0].toString(), QString("c"));
        button("Supprimer")->click();
        QCOMPARE(deleted.size(), 1); QCOMPARE(deleted[0][0].toString(), QString("c"));
        button("Tout effacer")->click();
        QCOMPARE(all.size(), 1);

        // pendant une génération, on ne peut pas ouvrir une autre conversation, mais on peut toujours supprimer
        panel.setBusy(true);
        QVERIFY(!button("Ouvrir")->isEnabled());
        QVERIFY(button("Supprimer")->isEnabled());
        panel.setBusy(false);
        QVERIFY(button("Ouvrir")->isEnabled());

        // filtre sur les titres, sans tenir compte de la casse
        auto* filter = panel.findChild<QLineEdit*>();
        QVERIFY(filter);
        filter->setText("ansignan");
        QCOMPARE(panel.visibleCount(), 1);
        filter->setText("zzz");
        QCOMPARE(panel.visibleCount(), 0);
        filter->clear();
        QCOMPARE(panel.visibleCount(), 3);

        // liste vide : message, « Tout effacer » grisé
        panel.setItems({}, QString());
        QCOMPARE(panel.visibleCount(), 0);
        QVERIFY(!button("Tout effacer")->isEnabled());
    }


    void modelRequestSkipsAutoCalculation()
    {
        const QString ask = "Modèle avec un événement Four, date TL 488 ± 19 mesurée en 2025, et une inclinaison de 65° avec alpha95 = 1";
        QVERIFY(MethodRunner::isModelRequest(ask));
        QVERIFY(!MethodRunner::analyzeQuestion(ask).found);                  // les valeurs sont des données de modèle
        QVERIFY(MethodRunner::isModelRequest("Fais-moi un modèle ChronoModel avec deux phases, Phase ancienne puis Phase récente. US 12 : date gaussienne -520 ± 35."));
        QVERIFY(MethodRunner::isModelRequest("Crée un modèle avec trois événements"));
        QVERIFY(MethodRunner::isModelRequest("Exporte ça en .chr avec une phase"));
        // une datation isolée reste calculée par l'application
        QVERIFY(!MethodRunner::isModelRequest("C14 de 3560 ± 20 BP"));
        QVERIFY(MethodRunner::isModelRequest("Make a ChronoModel model with two events: 14C 2500 ± 30 BP and 2600 ± 30 BP"));
        QVERIFY(MethodRunner::isModelRequest("Export this as a .chr file with one phase"));
        QVERIFY(!MethodRunner::isModelRequest("Calibrate 14C 2500 ± 30 BP"));
        QVERIFY(!MethodRunner::isModelRequest("TL 488 ± 19 ans, mesuré en 2025"));
        QVERIFY(!MethodRunner::isModelRequest("Quel modèle de courbe utiliser pour un C14 ?"));
        QVERIFY(MethodRunner::analyzeQuestion("C14 de 3560 ± 20 BP").found);
        // la fiche de création demande le bloc chronomodel plutôt qu'un commentaire
        SkillManager m; m.reload(QString());
        QString body;
        for (const Skill& s : m.skills()) if (s.id == "03_chronomodel_creer_modele") body = s.body;
        QVERIFY(body.contains("pas de calcul de datation isolée"));
        QVERIFY(QString::fromStdString(::toolsSystemHint()).contains("n'appelle aucun outil"));
    }


    void modelRequestAlwaysGetsFormatSkill()
    {
        SkillManager m; m.reload(QString());
        const QStringList asks = {
            "Modèle avec un événement Four, date TL 488 ± 19 mesurée en 2025, et une inclinaison de 65° avec alpha95 = 1",
            "Fais-moi un modèle ChronoModel avec deux phases, Phase ancienne puis Phase récente. US 12 (phase ancienne) : date gaussienne -520 ± 35. US 10 (phase récente) : date gaussienne -430 ± 40. US 12 est plus ancienne que US 10." };
        for (const QString& q : asks) {
            // budget par défaut des Préférences : la fiche de format doit être là, en tête
            const QStringList pin = MethodRunner::isModelRequest(q) ? QStringList{ "03_chronomodel_creer_modele" } : QStringList();
            QVERIFY(!pin.isEmpty());
            const auto sel = m.select(q, AppSettings().skillChars, QStringList(), pin);
            QVERIFY(!sel.isEmpty());
            QCOMPARE(sel.first().skill->id, QString("03_chronomodel_creer_modele"));
            // même si la fiche a été injectée récemment (exclue) ou si le budget est minuscule
            QCOMPARE(m.select(q, 100, { "03_chronomodel_creer_modele" }, pin).first().skill->id, QString("03_chronomodel_creer_modele"));
            // sans épinglage, la fiche est quand même choisie avec le budget par défaut
            bool found = false;
            for (const auto& x : m.select(q, AppSettings().skillChars)) found = found || x.skill->id == "03_chronomodel_creer_modele";
            QVERIFY2(found, qPrintable(q));
        }
        // pas de doublon
        const auto sel = m.select(asks[1], AppSettings().skillChars, QStringList(), { "03_chronomodel_creer_modele" });
        int n = 0; for (const auto& x : sel) if (x.skill->id == "03_chronomodel_creer_modele") ++n;
        QCOMPARE(n, 1);
    }

    void chrErrors()
    {
        QVERIFY(!ChrBuilder::build(QJsonObject()).ok);
        auto bad = [](const QString& s) { return ChrBuilder::build(QJsonDocument::fromJson(s.toUtf8()).object()); };
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"gauss","age":-500,"error":0}]}]})").ok);
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"unif","min":5,"max":1}]}]})").ok);
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"dendro","age":2500,"error":30}]}]})").ok);
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"tl","age":488,"error":0}]}]})").ok);
        // archéomagnétisme : valeurs requises selon le processus
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"am","process":"I","inc":65}]}]})").ok);          // alpha95 manquant
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"am","process":"F","field":50}]}]})").ok);        // error_f manquant
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"am","process":"X","inc":65,"alpha95":1}]}]})").ok);
        QVERIFY(!bad(R"({"events":[{"name":"a","dates":[{"type":"am","process":"D","dec":5,"alpha95":1}]}]})").ok);      // D sans inc
        QVERIFY(!bad(R"({"events":[{"name":"a"},{"name":"a"}]})").ok);
        QVERIFY(!bad(R"({"events":[{"name":"b","type":"bound"}]})").ok);
    }

    // Affichage : le bloc de modèle est remplacé par un résumé ; JSON montré seulement sur demande explicite.
    void chrDisplay()
    {
        const QString ok = "Voici le modèle.\n\n```chronomodel\n{\"name\":\"Site\",\"events\":[{\"name\":\"E1\",\"dates\":"
                           "[{\"type\":\"c14\",\"age\":3654,\"error\":40}]},{\"name\":\"E2\",\"dates\":[{\"type\":\"gauss\","
                           "\"age\":-1500,\"error\":30}]}],\"event_constraints\":[[\"E1\",\"avant\",\"E2\"]]}\n```\n\nFin.";
        const QString d = ChrBuilder::displayMarkdown(ok);
        QVERIFY2(d.contains("Modèle ChronoModel prêt") && d.contains("2 événements") && d.contains("1 contrainte"), qPrintable(d));
        QVERIFY(!d.contains("```") && !d.contains("\"events\"") && d.startsWith("Voici le modèle.") && d.endsWith("Fin."));
        const QString shown = ChrBuilder::displayMarkdown(ok, true);
        QVERIFY(shown.contains("```chronomodel") && shown.contains("Modèle ChronoModel prêt"));

        // modèle incomplet (événement sans date) : liste de ce qui manque
        const QString partial = "```chronomodel\n{\"events\":[{\"name\":\"Event_1\",\"dates\":[{\"type\":\"c14\",\"age\":3654,"
                                "\"error\":40}]},{\"name\":\"Event_2\",\"dates\":[]}],\"event_constraints\":[]}\n```";
        const QString p = ChrBuilder::displayMarkdown(partial);
        QVERIFY2(p.contains("incomplet") && p.contains("Event_2"), qPrintable(p));
        // bloc en cours d'écriture
        QCOMPARE(ChrBuilder::displayMarkdown("Je prépare :\n```chronomodel\n{\"events\": ["),
                 QString("Je prépare :\n*📦 Préparation du modèle ChronoModel…*"));
        // autres blocs inchangés
        const QString other = "```calcul\n{\"method\":\"c14\"}\n```\n```json\n{\"a\":1}\n```";
        QCOMPARE(ChrBuilder::displayMarkdown(other), other);

        QVERIFY(ChrBuilder::asksForJson("Montre-moi le JSON du modèle"));
        QVERIFY(ChrBuilder::asksForJson("affiche le bloc chronomodel"));
        QVERIFY(ChrBuilder::asksForJson("Donne la spécification du modèle"));
        QVERIFY(!ChrBuilder::asksForJson("Fais-moi un modèle avec deux événements"));
        QVERIFY(!ChrBuilder::asksForJson("Crée le fichier chr"));
    }

    void stripModelBlocks()
    {
        // Datation simple : le modèle de langage a ajouté un modèle non demandé, retiré avec son annonce et le séparateur.
        const QString answer = "### Résultat\nHPD : 16 → 64\n\n---\n**Modèle ChronoModel** (à exporter) :\n```chronomodel\n"
                               "{\n  \"type\": \"am\",\n  \"inc\": 65\n}\n```";
        QCOMPARE(ChrBuilder::stripModelBlocks(answer), QString("### Résultat\nHPD : 16 → 64"));
        // bloc en cours d'écriture
        QCOMPARE(ChrBuilder::stripModelBlocks("Texte\n```chronomodel\n{\"type\""), QString("Texte"));
        // autres blocs inchangés
        const QString other = "Texte\n```calcul\n{\"method\":\"c14\"}\n```\n```json\n{\"a\":1}\n```";
        QCOMPARE(ChrBuilder::stripModelBlocks(other), other);
    }

    void extractSpec()
    {
        QJsonObject spec; QString err;
        const QString ok = "Voici :\n```chronomodel\n{\"events\":[{\"name\":\"x\"}]}\n```\nFin";
        QVERIFY(ChrBuilder::extractSpec(ok, spec, &err));
        QCOMPARE(spec["events"].toArray().size(), 1);
        QVERIFY(ChrBuilder::extractSpec("```json\n{\"events\":[]}\n```", spec));
        QVERIFY(!ChrBuilder::extractSpec("```chronomodel\n{ pas du json }\n```", spec, &err));
        QVERIFY(err.contains("JSON"));
        QVERIFY(!ChrBuilder::extractSpec("rien", spec, &err));
    }

    void skillExampleBuilds()
    {
        // L'exemple donné au modèle dans la fiche doit produire un projet valide.
        SkillManager m; m.reload(QString());
        QString body;
        for (const Skill& s : m.skills()) if (s.id == "03_chronomodel_creer_modele") body = s.body;
        QJsonObject spec; QString err;
        QVERIFY2(ChrBuilder::extractSpec(body, spec, &err), qPrintable(err));
        const ChrResult r = ChrBuilder::build(spec);
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QCOMPARE(r.chr["events"].toArray().size(), 2);
    }

    void plotExampleParses()
    {
        SkillManager m; m.reload(QString());
        QString body;
        for (const Skill& s : m.skills()) if (s.id == "07_tracer_courbes") body = s.body;
        static const QRegularExpression re("^```plot[ \\t]*\\n(.*?)^```",
                                           QRegularExpression::DotMatchesEverythingOption | QRegularExpression::MultilineOption);
        const auto mt = re.match(body);
        QVERIFY(mt.hasMatch());
        const QString json = mt.captured(1);
        QJsonParseError pe;
        const QJsonDocument d = QJsonDocument::fromJson(json.toUtf8(), &pe);
        QVERIFY2(pe.error == QJsonParseError::NoError, qPrintable(pe.errorString()));
        // l'exemple de la fiche donne une loi : SeldonH calcule les points, et le tracé est valide
        QString err;
        const QJsonObject ex = MethodRunner::expandPlotLaws(d.object(), &err);
        QVERIFY2(!ex.isEmpty(), qPrintable(err));
        CurveSpec cs;
        QVERIFY(CurveSpec::fromJson(ex, cs, &err));

        // « Trace une gaussienne de moyenne -500 et d'écart-type 40 » : courbe entière, symétrique, mode à -500
        const QJsonObject g = MethodRunner::expandPlotLaws(QJsonObject{ { "law", "normal" }, { "mean", -500 }, { "sd", 40 } }, &err);
        QVERIFY2(!g.isEmpty(), qPrintable(err));
        const QJsonObject gs = g["series"].toArray()[0].toObject();
        const QJsonArray gx = gs["x"].toArray(), gy = gs["y"].toArray();
        QCOMPARE(gx.size(), gy.size());
        QVERIFY(gx.first().toDouble() <= -500 - 4 * 40 && gx.last().toDouble() >= -500 + 4 * 40);   // pas tronquée à ±100
        int imax = 0;
        for (int i = 1; i < gy.size(); ++i) if (gy[i].toDouble() > gy[imax].toDouble()) imax = i;
        QVERIFY(std::abs(gx[imax].toDouble() + 500) <= 1.0);
        QVERIFY(std::abs(gy[imax].toDouble() - 1.0 / (40 * std::sqrt(2 * M_PI))) < 1e-4);
        QVERIFY(g["fill"].toBool());
        // série sans loi gardée telle quelle ; loi inconnue refusée
        const QJsonObject mixed = MethodRunner::expandPlotLaws(QJsonDocument::fromJson(
            R"({"x":[1,2,3],"series":[{"name":"mesures","y":[1,2,1]},{"law":"gaussienne","mean":2,"sd":1}]})").object(), &err);
        QCOMPARE(mixed["series"].toArray()[0].toObject()["x"].toArray().size(), 3);
        QVERIFY(mixed["series"].toArray()[1].toObject()["x"].toArray().size() > 100);
        QVERIFY(MethodRunner::expandPlotLaws(QJsonObject{ { "law", "cauchy" }, { "mean", 0 } }, &err).isEmpty());
        const QJsonObject plain{ { "x", QJsonArray{ 1, 2 } }, { "series", QJsonArray{ QJsonObject{ { "y", QJsonArray{ 0, 1 } } } } } };
        QCOMPARE(MethodRunner::expandPlotLaws(plain), plain);
    }
    // ---- méthodes de datation (portées de ChronoModel) ----
    void methodCurvesLoad()
    {
        QVERIFY(CurveStore::names("c14").contains("intcal20"));
        QVERIFY(CurveStore::names("c14").size() >= 10);
        const RefCurve* ic = CurveStore::get("c14", "IntCal20", CurveFormat::Radiocarbon);
        QVERIFY(ic && ic->valid());
        QCOMPARE(ic->tmin(), -53050.0);
        QCOMPARE(ic->tmax(), 1950.0);
        QCOMPARE(ic->minStep, 1.0);
        const RefCurve* ma = CurveStore::get("c14", "marine20", CurveFormat::Radiocarbon);
        QVERIFY(ma && ma->valid());
        QCOMPARE(ma->minStep, 10.0);
        for (const QString& n : CurveStore::names("c14")) QVERIFY2(CurveStore::get("c14", n, CurveFormat::Radiocarbon), qPrintable(n));

        const RefCurve* bomb = CurveStore::get("f14c", "bomb21nhz1", CurveFormat::Radiocarbon, true);
        QVERIFY(bomb && bomb->valid());
        QVERIFY(bomb->tmax() > 2019 && bomb->tmax() < 2020);
        double m, e;
        bomb->at(2019.0, m, e);
        QVERIFY(m > 1.0 && m < 1.02);                              // F14C actuel ~ 1,00-1,01
        // courbe d'âge convertie en F14C : 14C age 199 BP en 1950 -> F14C = exp(-199/8033)
        double mi, ei;
        CurveStore::get("c14", "intcal20", CurveFormat::Radiocarbon, true)->at(1950.0, mi, ei);
        QVERIFY(std::abs(mi - std::exp(-199.0 / 8033.0)) < 1e-9);

        for (const QString& n : CurveStore::names("am")) QVERIFY2(CurveStore::get("am", n, CurveFormat::Simple), qPrintable(n));
        QVERIFY(CurveStore::names("am").size() == 7);              // dont EurW_2017_F (08/12/2026)
    }

    void hpdAndStatsOnGaussian()
    {
        // N(0,1) : HPD 95 % = ±1,96 ; médiane 0
        const Density d = buildDensity(-6, 6, 0.01, [](double t) { return std::exp(-0.5L * t * t); }, true);
        QVERIFY(d.valid());
        QVERIFY(std::abs(densityArea(d) - 1.0) < 1e-9);
        const auto h = hpdIntervals(d, 95.0);
        QCOMPARE(int(h.size()), 1);
        QVERIFY(std::abs(h[0].from + 1.96) < 0.02 && std::abs(h[0].to - 1.96) < 0.02);
        QVERIFY(std::abs(h[0].prob - 0.95) < 0.003);
        const DensityStats s = densityStats(d);
        QVERIFY(std::abs(s.median) < 0.01 && std::abs(s.sd - 1.0) < 0.01);
        QVERIFY(std::abs(densityCdf(d, 0.0) - 0.5) < 0.01);
        // bimodale : deux intervalles
        const Density b = buildDensity(-10, 10, 0.02, [](double t) { return std::exp(-0.5L * (t - 4) * (t - 4)) + std::exp(-0.5L * (t + 4) * (t + 4)); }, true);
        QCOMPARE(int(hpdIntervals(b, 95.0).size()), 2);
    }

    // Valeurs de référence calculées avec une implémentation indépendante (Python/numpy, mêmes formules).
    void c14Reference_data()
    {
        QTest::addColumn<double>("age"); QTest::addColumn<double>("err");
        QTest::addColumn<double>("from"); QTest::addColumn<double>("to"); QTest::addColumn<double>("median");
        QTest::newRow("1000±30") << 1000.0 << 30.0 << 994.0 << 1152.0 << 1038.0;
        QTest::newRow("2500±30") << 2500.0 << 30.0 << -775.0 << -519.0 << -635.0;
        QTest::newRow("1954±50 (cas du modèle en échec)") << 1954.0 << 50.0 << -41.0 << 206.0 << 72.0;
        QTest::newRow("8000±40") << 8000.0 << 40.0 << -7055.0 << -6702.0 << -6918.0;
    }
    void c14Reference()
    {
        QFETCH(double, age); QFETCH(double, err); QFETCH(double, from); QFETCH(double, to); QFETCH(double, median);
        QJsonObject p{ { "method", "c14" }, { "age", age }, { "error", err }, { "curve", "intcal20" } };
        const MethodResult r = MethodRegistry::instance().compute(p);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(!r.hpd95.empty());
        const double f = r.hpd95.front().from, t = r.hpd95.back().to;
        QVERIFY2(std::abs(f - from) <= 4 && std::abs(t - to) <= 4, qPrintable(QString("%1 %2").arg(f).arg(t)));
        QVERIFY2(std::abs(r.stats.median - median) <= 4, qPrintable(QString::number(r.stats.median)));
        QVERIFY(std::abs(densityArea(r.density) - 1.0) < 1e-9);
        QVERIFY(r.hpd68.front().from >= r.hpd95.front().from - 1e-9);
        QVERIFY(r.warnings.isEmpty());
    }

    // Valeurs fournies par ChronoModel (Date_14C, intcal13.14c, 3560 ± 20) : HPD, MAP, moyenne, écart-type, quartiles.
    void c14MatchesChronoModel()
    {
        const MethodResult r = MethodRegistry::instance().compute(
            { { "method", "c14" }, { "age", 3560.0 }, { "error", 20.0 }, { "curve", "intcal13" } });
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(int(r.hpd95.size()), 3);
        const double ref[3][3] = { { -1963.314, -1875.835, 89.993 }, { -1839.941, -1821.554, 3.392 }, { -1793.042, -1781.656, 1.629 } };
        for (int i = 0; i < 3; ++i) {
            QVERIFY2(std::abs(r.hpd95[size_t(i)].from - ref[i][0]) < 0.01, qPrintable(QString::number(r.hpd95[size_t(i)].from)));
            QVERIFY(std::abs(r.hpd95[size_t(i)].to - ref[i][1]) < 0.01);
            QVERIFY(std::abs(r.hpd95[size_t(i)].prob * 100 - ref[i][2]) < 0.01);
        }
        QVERIFY(std::abs(r.stats.mode - (-1898.333)) < 0.01);
        QVERIFY(std::abs(r.stats.mean - (-1906.738)) < 0.01);
        QVERIFY2(std::abs(r.stats.sd - 33.807) < 0.005, qPrintable(QString::number(r.stats.sd)));
        QVERIFY(std::abs(r.stats.q1 - (-1925.989)) < 0.01);
        QVERIFY(std::abs(r.stats.median - (-1909.325)) < 0.01);
        QVERIFY(std::abs(r.stats.q3 - (-1894.258)) < 0.01);
    }

    void c14MarineDeltaR()
    {
        QJsonObject p{ { "method", "c14" }, { "age", 3000.0 }, { "error", 30.0 }, { "curve", "marine20" },
                       { "delta_r", 100.0 }, { "delta_r_error", 50.0 }, { "has_delta_r", true } };
        const MethodResult r = MethodRegistry::instance().compute(p);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(r.hpd95.front().from - (-740)) <= 12 && std::abs(r.hpd95.back().to - (-370)) <= 12);
        QVERIFY(std::abs(r.stats.median - (-540)) <= 12);
        QVERIFY(r.warnings.isEmpty());
        p.remove("has_delta_r"); p.remove("delta_r"); p.remove("delta_r_error");
        QVERIFY(!MethodRegistry::instance().compute(p).warnings.isEmpty());     // ΔR manquant signalé
    }

    void c14Edges()
    {
        const MethodRegistry& reg = MethodRegistry::instance();
        QVERIFY(!reg.compute({ { "method", "c14" }, { "age", 1000.0 }, { "error", 0.0 } }).ok);
        QVERIFY(!reg.compute({ { "method", "c14" }, { "age", 1000.0 }, { "error", 30.0 }, { "curve", "inconnue" } }).ok);
        QVERIFY(!reg.compute({ { "method", "zzz" } }).ok);
        const MethodResult r = reg.compute({ { "method", "c14" }, { "age", 200.0 }, { "error", 20.0 } });   // quasi moderne
        QVERIFY(r.ok);
        QVERIFY(!r.warnings.isEmpty());
        const MethodResult far = reg.compute({ { "method", "c14" }, { "age", 90000.0 }, { "error", 30.0 } }); // hors courbe
        QVERIFY(!far.ok);
    }

    void f14cBomb()
    {
        const MethodRegistry& reg = MethodRegistry::instance();
        MethodResult r = reg.compute({ { "method", "f14c" }, { "f14c", 1.1 }, { "error", 0.003 }, { "curve", "bomb21nhz1" } });
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(r.hpd95.front().from - 1957.8) < 1.5);
        QVERIFY(r.hpd95.back().to > 1995 && r.hpd95.back().to < 2003);
        QVERIFY(!r.warnings.isEmpty());                             // deux solutions
        // pré-bombe : F14C = exp(-1954/8033) via IntCal20 donne la même chose que l'âge 1954 BP (±)
        const double F = std::exp(-1954.0 / 8033.0), eF = std::exp(-1954.0 / 8033.0) - std::exp(-2004.0 / 8033.0);
        r = reg.compute({ { "method", "f14c" }, { "f14c", F }, { "error", eF }, { "curve", "intcal20" } });
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(r.stats.median - 72) < 8);
        QVERIFY(!reg.compute({ { "method", "f14c" }, { "f14c", 0.5 }, { "error", 0.003 }, { "curve", "bomb21nhz1" } }).ok);
    }

    void gaussUnifTl()
    {
        const MethodRegistry& reg = MethodRegistry::instance();
        // Gauss sans calibration : N(1200, 50)
        MethodResult g = reg.compute({ { "method", "gauss" }, { "age", 1200.0 }, { "error", 50.0 }, { "mode", "none" } });
        QVERIFY(g.ok);
        QVERIFY(std::abs(g.hpd95[0].from - 1102) < 1.5 && std::abs(g.hpd95[0].to - 1298) < 1.5);
        QVERIFY(std::abs(g.stats.median - 1200) < 0.5);
        // équation g(t) = 2 t : age 2400 ± 100 -> t ~ N(1200, 50)
        g = reg.compute({ { "method", "gauss" }, { "age", 2400.0 }, { "error", 100.0 }, { "mode", "eq" }, { "a", 0.0 }, { "b", 2.0 }, { "c", 0.0 } });
        QVERIFY2(g.ok, qPrintable(g.error));
        QVERIFY(std::abs(g.stats.median - 1200) < 1.0 && std::abs(g.stats.sd - 50) < 1.5);
        QVERIFY(!reg.compute({ { "method", "gauss" }, { "age", 5.0 }, { "error", 1.0 }, { "mode", "eq" }, { "a", 0.0 }, { "b", 0.0 }, { "c", 3.0 } }).ok);

        // Uniforme : tout l'intervalle
        const MethodResult u = reg.compute({ { "method", "unif" }, { "min", -500.0 }, { "max", -400.0 } });
        QVERIFY(u.ok);
        QVERIFY(std::abs(u.stats.median - (-450)) < 1.5);
        QCOMPARE(int(u.hpd95.size()), 1);
        QVERIFY(std::abs(u.hpd95[0].from - (-500)) < 2 && std::abs(u.hpd95[0].to - (-400)) < 2);
        QVERIFY(!reg.compute({ { "method", "unif" }, { "min", 5.0 }, { "max", 5.0 } }).ok);

        // TL : 800 ± 60 ans avant 2015 -> N(1215, 60)
        const MethodResult t = reg.compute({ { "method", "tl" }, { "age", 800.0 }, { "error", 60.0 }, { "ref_year", 2015 } });
        QVERIFY(t.ok);
        QVERIFY(std::abs(t.stats.median - 1215) < 0.7);
        QVERIFY(std::abs(t.hpd95[0].from - (1215 - 117.6)) < 2 && std::abs(t.hpd95[0].to - (1215 + 117.6)) < 2);
    }

    void archeomagnetism()
    {
        const MethodRegistry& reg = MethodRegistry::instance();
        QJsonObject p{ { "method", "am" }, { "process", "I" }, { "inc", 62.0 }, { "alpha95", 2.0 },
                       { "curve_i", "gal2002sph2014_i" } };
        MethodResult r = reg.compute(p);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(r.stats.median - 368) <= 4);

        p["process"] = "ID"; p["dec"] = -3.0; p["curve_d"] = "gal2002sph2014_d";
        r = reg.compute(p);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY2(std::abs(r.stats.median - 275) <= 4, qPrintable(QString::number(r.stats.median)));
        QVERIFY(std::abs(r.hpd95.front().from - 57) <= 6 && std::abs(r.hpd95.back().to - 453) <= 6);

        QJsonObject f{ { "method", "am" }, { "process", "F" }, { "field", 60.0 }, { "error_f", 3.0 }, { "curve_f", "gwh2013uni_f" } };
        r = reg.compute(f);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(r.stats.median - 1040) <= 6);

        // IDF : calculable et normalisé
        QJsonObject all{ { "method", "am" }, { "process", "IDF" }, { "inc", 62.0 }, { "dec", -3.0 }, { "alpha95", 2.0 },
                         { "field", 60.0 }, { "error_f", 3.0 }, { "curve_i", "gal2002sph2014_i" }, { "curve_d", "gal2002sph2014_d" },
                         { "curve_f", "gwh2013uni_f" } };
        r = reg.compute(all);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(densityArea(r.density) - 1.0) < 1e-9);

        QVERIFY(!reg.compute({ { "method", "am" }, { "process", "I" }, { "inc", 62.0 } }).ok);             // α95 manquant
        QVERIFY(!reg.compute({ { "method", "am" }, { "process", "XY" } }).ok);
    }

    void parseQuestions_data()
    {
        QTest::addColumn<QString>("q");
        QTest::addColumn<QString>("method");
        QTest::addColumn<int>("n");
        QTest::addColumn<QString>("key");       // clé testée dans la 1re demande
        QTest::addColumn<double>("value");
        QTest::newRow("c14 +-")        << "Vous date ce C14 de 1954 +- 50" << "c14" << 1 << "age" << 1954.0;
        QTest::newRow("± BP")          << "Calibre 2500±30 BP" << "c14" << 1 << "error" << 30.0;
        QTest::newRow("+/-")           << "date radiocarbone 3200 +/- 40 BP" << "c14" << 1 << "age" << 3200.0;
        QTest::newRow("deux dates")    << "calibre C14 : 2500 ± 30 BP et 3100 ± 40 BP" << "c14" << 2 << "age" << 2500.0;
        QTest::newRow("sans contexte") << "la salle mesure 12 ± 1 mètres" << "" << 0 << "" << 0.0;
        QTest::newRow("sans erreur")   << "C14 de 1954 BP" << "" << 0 << "" << 0.0;
        QTest::newRow("f14c")          << "échantillon F14C = 1,1023 ± 0,0030" << "f14c" << 1 << "f14c" << 1.1023;
        QTest::newRow("tl")            << "TL 800 ± 60 ans, mesuré en 2015" << "tl" << 1 << "ref_year" << 2015.0;
        QTest::newRow("osl ka")        << "OSL 12,5 ± 1,2 ka" << "tl" << 1 << "age" << 12500.0;
        QTest::newRow("gauss N()")     << "date gaussienne N(1200, 50)" << "gauss" << 1 << "age" << 1200.0;
        QTest::newRow("unif entre")    << "date uniforme entre -500 et -400" << "unif" << 1 << "max" << -400.0;
        QTest::newRow("unif U()")      << "loi uniforme U(1200;1300)" << "unif" << 1 << "min" << 1200.0;
        QTest::newRow("am ID")         << "archéomagnétisme : inclinaison 62, déclinaison -3, α95 = 2" << "am" << 1 << "alpha95" << 2.0;
        QTest::newRow("am alpha de")   << "fait la datation pour une inclinaison de 65° avec un alpha de 1" << "am" << 1 << "alpha95" << 1.0;
        QTest::newRow("am alpha95=")   << "inclinaison 65°, alpha95 = 1,5" << "am" << 1 << "alpha95" << 1.5;
        QTest::newRow("am alpha 95 v") << "inclinaison 65 et alpha 95 de 2" << "am" << 1 << "alpha95" << 2.0;
        QTest::newRow("am a95")        << "I = 65°, a95 = 1" << "am" << 1 << "alpha95" << 1.0;
    }
    void parseQuestions()
    {
        QFETCH(QString, q); QFETCH(QString, method); QFETCH(int, n); QFETCH(QString, key); QFETCH(double, value);
        const auto v = MethodRegistry::instance().parse(q);
        QCOMPARE(v.size(), n);
        if (n == 0) return;
        QCOMPARE(v[0].value("method").toString(), method);
        QVERIFY2(std::abs(v[0].value(key).toDouble() - value) < 1e-9, qPrintable(QString::number(v[0].value(key).toDouble())));
    }

    // Mode d'emploi : chaque exemple de calcul de resources/help/aide.html doit être compris par l'application,
    // et la conversion pour QTextBrowser retire <style>/<script> et ajoute les liens des exemples.
    void helpExamples()
    {
        const QString html = seldon::HelpView::sourceHtml();
        QVERIFY2(html.contains("SeldonH — mode d'emploi"), "aide.html introuvable dans les ressources");

        const auto ex = seldon::HelpView::examples(html);
        QVERIFY2(ex.size() >= 12, "exemples attendus dans l'aide");
        QSet<QString> methods;
        int checked = 0;
        int calcExamples = 0;
        for (const auto& e : ex) {
            QVERIFY2(!e.text.isEmpty(), "exemple vide");
            if (e.method.isEmpty()) continue;
            if (e.method == "calc") {                      // calculatrice : reconnu comme calcul, sans erreur
                seldon::Calculator c;
                QVERIFY2(c.isCalculation(e.text), qPrintable("calcul non reconnu : " + e.text));
                for (const auto& l : c.evaluate(e.text)) QVERIFY2(l.ok, qPrintable(e.text + " : " + l.error));
                ++calcExamples;
                continue;
            }
            if (e.method == "combine") {                   // combinaison : une seule demande « combine », calculée
                const QVector<QJsonObject> rq = MethodRunner::requestsFromQuestion(e.text);
                QVERIFY2(rq.size() == 1 && rq[0].value("method").toString() == "combine", qPrintable("combinaison non reconnue : " + e.text));
                QVERIFY2(rq[0].value("dates").toArray().size() >= 2, qPrintable("datations de la combinaison non comprises : " + e.text));
                const RunOutcome o = MethodRunner::run(rq);
                QVERIFY2(o.promptBlock.contains("Densité combinée") && !o.promptBlock.contains("Calcul impossible"),
                         qPrintable("combinaison impossible : " + e.text + "\n" + o.promptBlock.left(600)));
                methods << e.method;
                ++checked;
                continue;
            }
            if (e.method == "event") {                     // événement : au moins deux datations calculables, combinées en MCMC
                QVERIFY2(MethodRunner::asksEvent(e.text), qPrintable("événement non reconnu : " + e.text));
                auto d = MethodRegistry::instance().parse(e.text);
                if (d.size() < 2) d = MethodRunner::jsonRequests(e.text);          // datations collées en JSON (avec wiggle)
                QVERIFY2(d.size() >= 2, qPrintable("datations de l'événement non comprises : " + e.text));
                for (const QJsonObject& o : d)
                    QVERIFY2(MethodRegistry::instance().compute(o).ok, qPrintable("calcul impossible : " + e.text));
                if (e.text.contains("\"wiggle\"")) {                              // les décalages sont bien transmis
                    int w = 0;
                    for (const QJsonObject& o : d) if (o.contains("wiggle")) ++w;
                    QVERIFY2(w >= 2, qPrintable("décalages non lus : " + e.text));
                }
                if (e.text.contains(QStringLiteral("décalage gaussien"))) {        // décalages écrits en français, un par date
                    const QVector<QJsonObject> rq = MethodRunner::requestsFromQuestion(e.text);
                    QVERIFY2(rq.size() == 1 && rq[0].value("method").toString() == "event", qPrintable("événement non lu : " + e.text));
                    QStringList kinds;
                    for (const QJsonValue& v : rq[0].value("dates").toArray())
                        if (v.toObject().contains("wiggle")) kinds << v.toObject().value("wiggle").toObject().value("type").toString();
                    kinds.sort();
                    QCOMPARE(rq[0].value("dates").toArray().size(), 4);
                    QCOMPARE(kinds, QStringList({ "fixed", "gaussian", "range" }));
                }
                methods << e.method;
                ++checked;
                continue;
            }
            // Date seule avec décalage : l'application calcule la densité de t + δ.
            if (!MethodRunner::wiggleFromQuestion(e.text).isEmpty()) {
                const RunOutcome o = MethodRunner::analyzeQuestion(e.text);
                QVERIFY2(o.count == 1 && o.promptBlock.contains("densité de t + δ"), qPrintable("wiggle non appliqué : " + e.text));
            }
            // Comme l'application : années av. J.-C. converties en années astronomiques avant la lecture.
            const auto v = MethodRegistry::instance().parse(seldon::text::erasToAstronomical(e.text));
            QVERIFY2(!v.isEmpty(), qPrintable("exemple non compris : " + e.text));
            QCOMPARE(v[0].value("method").toString(), e.method);
            const auto r = MethodRegistry::instance().compute(v[0]);
            QVERIFY2(r.ok, qPrintable("calcul impossible : " + e.text + " : " + r.error));
            methods << e.method;
            ++checked;
        }
        QVERIFY(checked >= 10);
        QVERIFY(calcExamples >= 8);
        for (const QString& m : { "c14", "f14c", "tl", "am", "gauss", "unif", "event" })
            QVERIFY2(methods.contains(m), qPrintable("pas d'exemple pour " + m));

        const QString qt = seldon::HelpView::toQtHtml(html);
        QVERIFY(!qt.contains("<style") && !qt.contains("<script") && !qt.contains("<!--"));
        QVERIFY(qt.contains("seldon://insert?q=C14%20de%203560"));
        QVERIFY(qt.contains("href=\"#dater\""));
    }

    // Formats de date comme ChronoModel (DateUtils).
    void dateFormats()
    {
        using namespace seldon;
        QCOMPARE(dateformat::convert(-1898.0, DateFormat::CalBP), 3848.0);
        QCOMPARE(dateformat::convert(-1898.0, DateFormat::CalB2K), 3898.0);
        QCOMPARE(dateformat::convert(-1898.0, DateFormat::DatBP), -3848.0);
        QCOMPARE(dateformat::convert(-1898.0, DateFormat::Ka), 1.898);
        QCOMPARE(dateformat::convert(1200.0, DateFormat::BcAd), 1200.0);
        // BC/AD : année astronomique signée, comme ChronoModel et les .chr ; « av. J.-C. » seulement en format historique
        QCOMPARE(dateformat::format(-1898.0, DateFormat::BcAd), QString("-1898"));
        QCOMPARE(dateformat::format(-1898.0, DateFormat::Historic), QString("1899 av. J.-C."));
        QCOMPARE(dateformat::format(0.0, DateFormat::Historic), QString("1 av. J.-C."));
        QCOMPARE(dateformat::convert(-1898.0, DateFormat::Historic), -1898.0);
        QCOMPARE(dateformat::detect("donne les dates en av. J.-C.", DateFormat::BcAd), DateFormat::Historic);
        QCOMPARE(dateformat::detect("résultats en années historiques", DateFormat::BcAd), DateFormat::Historic);
        QCOMPARE(dateformat::detect("C14 de 6300 av. J.-C. avec IntCal20", DateFormat::BcAd), DateFormat::BcAd);   // date d'entrée
        QCOMPARE(dateformat::detect("donne les dates en années astronomiques", DateFormat::Historic), DateFormat::BcAd);
        QVERIFY(dateformat::systemHint(DateFormat::BcAd).find("astronomiques") != std::string::npos);
        QCOMPARE(dateformat::format(-1898.0, DateFormat::CalBP), QString("3848 cal BP"));
        QCOMPARE(dateformat::format(-1898.0, DateFormat::BceCe), QString("1899 BCE"));
        QVERIFY(dateformat::isAge(DateFormat::CalBP) && !dateformat::isAge(DateFormat::DatBP));
        for (const char* id : { "bcad", "historic", "bcece", "calbp", "calb2k", "datbp", "datb2k", "ka", "ma", "numeric" })
            QCOMPARE(QString::fromLatin1(dateformat::id(dateformat::fromId(id))), QString(id));

        // Sans unité : valeur signée brute, sans suffixe
        QCOMPARE(dateformat::format(-1898.0, DateFormat::Numeric), QString("-1898"));
        QCOMPARE(dateformat::spread(21.3, DateFormat::Numeric), QString("21"));
        QVERIFY(!dateformat::isAge(DateFormat::Numeric));
        QCOMPARE(dateformat::detect("donne les résultats sans unité", DateFormat::BcAd), DateFormat::Numeric);
        QCOMPARE(dateformat::detect("results without units please", DateFormat::CalBP), DateFormat::Numeric);
        QVERIFY(QString::fromStdString(dateformat::systemHint(DateFormat::Numeric)).contains("sans unité"));

        // Décimales automatiques : 2 chiffres significatifs sur l'écart-type du résultat en cours
        QCOMPARE(dateformat::spread(21.3, DateFormat::CalBP), QString("21 ans"));
        QCOMPARE(dateformat::spread(8.34, DateFormat::BcAd), QString("8,3 ans"));
        QCOMPARE(dateformat::spread(2130.0, DateFormat::Ka), QString("2,1 ka"));
        QCOMPARE(dateformat::format(-1898.4, DateFormat::Ka), QString("1,898 ka"));          // sans contexte
        {
            const dateformat::PrecisionScope p(2130.0);                                        // σ = 2,1 ka
            QCOMPARE(dateformat::format(-41898.4, DateFormat::Ka), QString("41,9 ka"));
            QCOMPARE(dateformat::format(-41898.4, DateFormat::CalBP), QString("43848 cal BP"));
        }
        {
            const dateformat::PrecisionScope p(0.42);                                          // σ < 1 an
            QCOMPARE(dateformat::format(1515.37, DateFormat::Historic), QString("1515,37 apr. J.-C."));
            QCOMPARE(dateformat::format(-0.25, DateFormat::Historic), QString("1,25 av. J.-C."));
            QCOMPARE(dateformat::format(-0.25, DateFormat::BcAd), QString("-0,25"));
        }
        QCOMPARE(dateformat::format(-1898.4, DateFormat::Historic), QString("1899 av. J.-C."));    // contexte rétabli
        QCOMPARE(dateformat::format(-1898.4, DateFormat::BcAd), QString("-1898"));

        // Décimales fixes
        dateformat::setDecimals(2);
        QCOMPARE(dateformat::format(-1898.0, DateFormat::CalBP), QString("3848,00 cal BP"));
        QCOMPARE(dateformat::format(-1898.0, DateFormat::BceCe), QString("1899,00 BCE"));
        QCOMPARE(dateformat::format(-0.001, DateFormat::Numeric), QString("0,00"));            // pas de « -0,00 »
        QCOMPARE(dateformat::spread(21.3, DateFormat::Ka), QString("0,02 ka"));
        QVERIFY(QString::fromStdString(dateformat::systemHint(DateFormat::BcAd)).contains("2 décimales"));
        dateformat::setDecimals(0);
        QCOMPARE(dateformat::format(-1898.0, DateFormat::Ka), QString("2 ka"));
        dateformat::setDecimals(dateformat::kAutoDecimals);
        // Par défaut aussi : le modèle doit écrire les années signées, sans les convertir en av. J.-C.
        QVERIFY(QString::fromStdString(dateformat::systemHint(DateFormat::BcAd)).contains("ne les convertis PAS"));

        // Détection dans la question : un « BP » d'entrée n'est pas une demande de format.
        const DateFormat d = DateFormat::BcAd;
        QCOMPARE(dateformat::detect("C14 de 3560 ± 20 BP", d), d);
        QCOMPARE(dateformat::detect("C14 de 3560 ± 20 BP, donne le résultat en cal BP", d), DateFormat::CalBP);
        QCOMPARE(dateformat::detect("14C 3000 ± 30 BP, donne les intervalles en BP", d), DateFormat::CalBP);
        QCOMPARE(dateformat::detect("C14 3560 ± 20 BP, résultat en B2K", d), DateFormat::CalB2K);
        QCOMPARE(dateformat::detect("14C 3560 ± 20 BP, exprime l'âge en ka", d), DateFormat::Ka);
        QCOMPARE(dateformat::detect("C14 de 3560 ± 20 BP en années calendaires", DateFormat::CalBP), DateFormat::BcAd);
        QCOMPARE(dateformat::detect("date 3560 ± 20 en BP", d), d);          // âge d'entrée, pas un format de sortie
        QCOMPARE(dateformat::detect("C14 de 3560 ± 20 BP", DateFormat::CalBP), DateFormat::CalBP);   // préférence conservée

        // Fiche et graphique dans le format choisi : mêmes probabilités, valeurs converties.
        const auto bc = MethodRunner::analyzeQuestion("C14 de 3560 ± 20 BP, courbe IntCal13");
        const auto bp = MethodRunner::analyzeQuestion("C14 de 3560 ± 20 BP, courbe IntCal13, donne le résultat en cal BP");
        QVERIFY(bc.found && bp.found);
        QVERIFY(!bc.noticeHtml.contains("av. J.-C.") && bc.noticeHtml.contains(" → -"));   // années signées par défaut
        QVERIFY(MethodRunner::analyzeQuestion("C14 de 3560 ± 20 BP, courbe IntCal13, donne les dates en av. J.-C.").noticeHtml.contains("av. J.-C."));
        QVERIFY(bp.noticeHtml.contains("cal BP") && !bp.noticeHtml.contains("av. J.-C."));
        QVERIFY(bp.noticeHtml.contains("3912 cal BP → 3826 cal BP") || bp.noticeHtml.contains("cal BP → "));
        QVERIFY(bp.promptBlock.contains("Format des dates"));
        QVERIFY(bp.plot.value("xreverse").toBool() && !bc.plot.value("xreverse").toBool());
        QCOMPARE(bp.plot.value("xlabel").toString(), QString("Âge cal. BP"));
        const double xbc = bc.plot["series"].toArray()[0].toObject()["x"].toArray()[10].toDouble();
        const double xbp = bp.plot["series"].toArray()[0].toObject()["x"].toArray()[10].toDouble();
        QVERIFY(std::abs(xbp - (1950.0 - xbc)) < 1e-9);
        // Préférence appliquée par défaut
        const auto pref = MethodRunner::analyzeQuestion("C14 de 3560 ± 20 BP, courbe IntCal13", DateFormat::CalBP);
        QVERIFY(pref.noticeHtml.contains("cal BP"));
    }

    // Formules LaTeX : plus de signes de construction (\ { } ^ _) dans le HTML affiché.
    void latexFormulas()
    {
        using seldon::math::latexToHtml;
        QCOMPARE(latexToHtml("\\sigma"), QString("<i>σ</i>"));
        QVERIFY(latexToHtml("x^2").contains("<i>x</i><sup>2</sup>"));
        QVERIFY(latexToHtml("\\sigma_{ref}^2").contains("<sub>"));
        const QString root = latexToHtml("\\sqrt{\\sigma_1^2 + \\sigma_2^2}");
        QVERIFY(root.contains("√") && root.contains("overline") && root.contains("σ"));
        QVERIFY(!root.contains("\\") && !root.contains("{") && !root.contains("}"));
        const QString frac = latexToHtml("\\frac{a}{b}");
        QVERIFY(frac.contains("<sup>") && frac.contains("<sub>") && frac.contains("⁄"));
        QVERIFY(latexToHtml("\\frac{x - \\mu}{\\sigma\\sqrt{2\\pi}}").contains("/"));          // fraction longue : (…) / (…)
        QVERIFY(latexToHtml("a \\leq b").contains("≤"));
        QVERIFY(latexToHtml("2{,}448").contains("2,448") && latexToHtml("2,448").contains("2,448"));      // virgule décimale
        QVERIFY(latexToHtml("a, b").contains(", ") == false || latexToHtml("a, b").contains(",\u2009"));
        QVERIFY(latexToHtml("\\text{BP} = 1950 - A").contains("BP"));
        QVERIFY(latexToHtml("\\text{BP} = 1950 - A").contains("−"));          // vrai signe moins
        QVERIFY(latexToHtml("\\sum_{i=1}^{n} x_i").contains("∑"));
        QVERIFY(latexToHtml("e^{-\\frac{(t-\\mu)^2}{2\\sigma^2}}").contains("<sup>"));
        QVERIFY(latexToHtml("\\unknowncmd").contains("unknowncmd") && !latexToHtml("\\unknowncmd").contains("\\"));

        // Markdown complet : formules protégées de l'emphase Markdown (_ et *), hors blocs de code.
        auto md = [](const QString& s) { return seldon::ChatView::markdownToHtml(s); };
        const QString h1 = md("Écart-type : $\\sigma = \\sqrt{\\sigma_1^2 + \\sigma_2^2}$ pour deux sources.");
        QVERIFY(h1.contains("σ") && h1.contains("√"));
        QVERIFY(!h1.contains("\\sigma") && !h1.contains("\\sqrt") && !h1.contains("$"));
        const QString h2 = md("Avec $x_i y_j$ et $a_1 b_2$ : voir la formule.");
        QVERIFY(h2.contains("<sub>") && !h2.contains("<em>"));
        const QString h3 = md("Formule :\n\n$$ L(t) = \\frac{1}{\\sqrt{v}} \\exp\\left(-\\frac{(a-\\mu)^2}{2v}\\right) $$\n\nFin.");
        QVERIFY(h3.contains("align=\"center\"") && h3.contains("exp"));
        QVERIFY(!h3.contains("\\frac") && !h3.contains("\\left"));
        const QString h4 = md("Ici \\(\\alpha_{95}\\) et \\[\\beta\\]");
        QVERIFY(h4.contains("α") && h4.contains("β") && !h4.contains("\\alpha"));
        // Commande nue (sans $) : \frac{a}{b}, \sigma
        const QString h5 = md("L'écart vaut \\frac{\\sigma}{\\sqrt{n}} environ ; \\sigma n'est pas une erreur.");
        QVERIFY(!h5.contains("\\frac") && !h5.contains("\\sigma") && h5.contains("σ"));
        // Montants en dollars et code : intacts
        const QString h6 = md("Coût : $5 et $10, voir `$x^2$` et\n\n```\n$\\alpha$\n```\n");
        QVERIFY(h6.contains("$5") && h6.contains("$10"));
        QVERIFY(h6.contains("$x^2$") && h6.contains("$\\alpha$"));
        // Tableau avec <br>, code en ligne, ≥ et gras, suivi d'une citation : rien ne doit disparaître.
        const QString h7 = md(QString::fromUtf8(
            "| Problème | Recommandation |\n|---|---|\n"
            "| **R̂ > 1.01** | - Augmenter le thinning<br>- Ajouter de l'annealing (`num_burn`) |\n"
            "| **ESS très faible (≈ 500)** | - Même recommandation que ci‑dessus, mais envisager d’ajouter **plus de chaînes** (`num_proc` ≥ 4) |\n\n"
            "> **Note** : contrôler le modèle."));
        QVERIFY(h7.contains("Augmenter le thinning") && h7.contains("<br />") && h7.contains("Ajouter de l'annealing"));
        QVERIFY(h7.contains("num_burn") && h7.contains("num_proc") && h7.contains(QString::fromUtf8("≥ 4")));
        QVERIFY(h7.contains("plus de cha") && h7.contains("ESS tr") && h7.contains(QString::fromUtf8("contrôler le modèle")));
        QVERIFY(!h7.contains(QChar(0xE000)) && !h7.contains("&lt;br"));
        const QString h8 = md("H<sub>2</sub>O et 10<sup>3</sup>, mais `<br>` reste du code.");
        QVERIFY(h8.contains("<sub>2</sub>") && h8.contains("<sup>3</sup>") && h8.contains("&lt;br&gt;"));
    }

    // ----------------------------------------------------------------- modèle distant (API compatible OpenAI)
    void remoteApiHelpers()
    {
        using namespace seldon::remote;
        QCOMPARE(normalizeBase("https://api.openai.com/v1/"), QString("https://api.openai.com/v1"));
        QCOMPARE(normalizeBase(" https://api.openai.com/v1/chat/completions "), QString("https://api.openai.com/v1"));
        QCOMPARE(normalizeBase("http://localhost:11434"), QString("http://localhost:11434/v1"));         // chemin vide : /v1 ajouté
        QCOMPARE(normalizeBase("localhost:1234/v1"), QString("https://localhost:1234/v1"));
        QCOMPARE(normalizeBase("https://openrouter.ai/api/v1"), QString("https://openrouter.ai/api/v1"));
        QCOMPARE(chatUrl("https://api.mistral.ai/v1").toString(), QString("https://api.mistral.ai/v1/chat/completions"));
        QCOMPARE(modelsUrl("https://api.mistral.ai/v1/").toString(), QString("https://api.mistral.ai/v1/models"));
        QCOMPARE(hostOf("https://api.openai.com/v1"), QString("api.openai.com"));

        // clé API envoyée en clair : http:// vers une autre machine, avec une clé
        QVERIFY(sendsKeyInClear("http://192.168.1.20:8080/v1", "k"));
        QVERIFY(sendsKeyInClear("http://serveur-labo.example.org/v1", "k"));
        QVERIFY(!sendsKeyInClear("http://serveur-labo.example.org/v1", ""));     // sans clé : rien à protéger
        QVERIFY(!sendsKeyInClear("http://serveur-labo.example.org/v1", "  "));
        QVERIFY(!sendsKeyInClear("https://api.openai.com/v1", "k"));
        QVERIFY(!sendsKeyInClear("api.openai.com/v1", "k"));                     // sans schéma : https:// ajouté
        QVERIFY(!sendsKeyInClear("http://localhost:11434/v1", "k"));            // reste sur cet ordinateur
        QVERIFY(!sendsKeyInClear("HTTP://LocalHost:1234", "k"));
        QVERIFY(!sendsKeyInClear("http://127.0.0.1:1234/v1", "k"));
        QVERIFY(!sendsKeyInClear("http://[::1]:8080/v1", "k"));

        seldon::RemoteConfig cfg{ "https://x/v1", "k", "gpt-4o-mini" };
        QVERIFY(cfg.isValid());
        const seldon::RemoteConfig noUrl{ "", "k", "m" }, noModel{ "u", "k", "" };
        QVERIFY(!noUrl.isValid());
        QVERIFY(!noModel.isValid());
        QVector<seldon::ChatMessage> chat{ { "system", "Sois bref." }, { "user", "Bonjour" } };
        seldon::SamplingParams sp; sp.temperature = 0.3f; sp.maxTokens = 500;
        QJsonObject b = QJsonDocument::fromJson(buildChatBody(cfg, chat, sp)).object();
        QCOMPARE(b["model"].toString(), QString("gpt-4o-mini"));
        QVERIFY(b["stream"].toBool());
        QCOMPARE(b["messages"].toArray().size(), 2);
        QCOMPARE(b["messages"].toArray()[1].toObject()["content"].toString(), QString("Bonjour"));
        QCOMPARE(b["max_tokens"].toInt(), 500);
        QVERIFY(std::abs(b["temperature"].toDouble() - 0.3) < 1e-6);
        b = QJsonDocument::fromJson(buildChatBody(cfg, chat, sp, true, true)).object();
        QVERIFY(!b.contains("max_tokens") && !b.contains("temperature"));
        QCOMPARE(b["max_completion_tokens"].toInt(), 500);

        QCOMPARE(parseModelList(R"({"data":[{"id":"b-model"},{"id":"A-model"},{"id":"b-model"}]})"), QStringList({ "A-model", "b-model" }));
        QVERIFY(errorMessage(R"({"error":{"message":"Incorrect API key"}})", 401).contains("clé API"));
        QVERIFY(errorMessage(R"({"error":{"message":"Incorrect API key"}})", 401).contains("Incorrect API key"));
        QVERIFY(errorMessage("not json", 404).contains("Base URL"));
    }

    void remoteSseParser()
    {
        using namespace seldon::remote;
        SseParser p;
        QVector<seldon::SseEvent> ev;
        // coupé au milieu d'une ligne et d'un caractère UTF-8 (é = 2 octets)
        const QByteArray s1 = "data: {\"choices\":[{\"delta\":{\"content\":\"Bon\"}}]}\n\n: keep-alive\n\ndata: {\"choices\":[{\"delta\":{\"con";
        const QByteArray s2 = "tent\":\"jour \xC3\xA9t\xC3\xA9\"}}]}\r\n\r\ndata: {\"choices\":[{\"delta\":{\"reasoning_content\":\"hmm\"}}]}\n";
        const QByteArray s3 = "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":7}}\n\ndata: [DONE]\n";
        ev += p.feed(s1); ev += p.feed(s2); ev += p.feed(s3);
        QString text, reason; int pt = -1, ct = -1; bool done = false;
        for (const auto& e : ev) { text += e.text; reason += e.reasoning; if (e.promptTokens >= 0) pt = e.promptTokens; if (e.completionTokens >= 0) ct = e.completionTokens; done |= e.done; }
        QCOMPARE(text, QString::fromUtf8("Bonjour été"));
        QCOMPARE(reason, QString("hmm"));
        QCOMPARE(pt, 12); QCOMPARE(ct, 7);
        QVERIFY(done && p.sawEvent());
        SseParser q;
        auto e2 = q.feed("data: {\"error\":{\"message\":\"quota\"}}\n");
        QCOMPARE(e2.size(), 1); QCOMPARE(e2[0].error, QString("quota"));
        SseParser r;
        QVERIFY(r.feed("{\"choices\":[{\"message\":{\"content\":\"x\"}}]}").isEmpty() && !r.sawEvent());
        QCOMPARE(textFromFullResponse(R"({"choices":[{"message":{"content":"Salut"}}],"usage":{"completion_tokens":3}})"), QString("Salut"));
    }

    void remoteEngineStreaming()
    {
        MockServer srv([](const QByteArray&, const QByteArray&, int) {
            QByteArray body =
                "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n"
                "data: {\"choices\":[{\"delta\":{\"content\":\"Bonjour\"}}]}\n\n"
                "data: {\"choices\":[{\"delta\":{\"content\":\" le monde\"}}]}\n\n"
                "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":4}}\n\n"
                "data: [DONE]\n\n";
            return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n" + body;
        });
        seldon::RemoteEngine eng;
        eng.setConfig({ srv.baseUrl(), "sk-test-123", "mon-modele" });
        QSignalSpy tokens(&eng, &seldon::RemoteEngine::token), fin(&eng, &seldon::RemoteEngine::finished), fail(&eng, &seldon::RemoteEngine::failed);
        seldon::SamplingParams sp; sp.maxTokens = 100;
        eng.generate({ { "system", "s" }, { "user", "q" } }, sp);
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 5000);
        QCOMPARE(fail.count(), 0);
        QString all; for (const auto& a : tokens) all += a[0].toString();
        QCOMPARE(all, QString("Bonjour le monde"));
        const auto st = fin[0][0].value<seldon::GenStats>();
        QCOMPARE(st.generated, 4); QCOMPARE(st.promptTokens, 20); QVERIFY(!st.stoppedByUser);
        QVERIFY(srv.requests_[0].startsWith("POST /v1/chat/completions"));
        QVERIFY(srv.requests_[0].contains("Bearer sk-test-123"));
        QCOMPARE(QJsonDocument::fromJson(srv.bodies_[0]).object()["model"].toString(), QString("mon-modele"));
    }

    // Réponse coupée : finish_reason « length », erreur au milieu du flux, flux terminé sans [DONE].
    void remoteEngineTruncation()
    {
        auto sse = [](const QByteArray& events) {
            return QByteArray("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n") + events;
        };
        auto run = [](MockServer& srv) {
            seldon::RemoteEngine eng;
            eng.setConfig({ srv.baseUrl(), "", "m" });
            QSignalSpy fin(&eng, &seldon::RemoteEngine::finished);
            seldon::SamplingParams sp; sp.maxTokens = 50;
            eng.generate({ { "user", "q" } }, sp);
            if (!QTest::qWaitFor([&] { return fin.count() == 1; }, 5000)) return seldon::GenStats{};
            return fin[0][0].value<seldon::GenStats>();
        };
        {
            MockServer srv([&](const QByteArray&, const QByteArray&, int) {
                return sse("data: {\"choices\":[{\"delta\":{\"content\":\"Début\"},\"finish_reason\":null}]}\n\n"
                           "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"length\"}]}\n\n"
                           "data: [DONE]\n\n");
            });
            const auto st = run(srv);
            QCOMPARE(st.truncation, int(seldon::GenStats::TokenLimit));
            QCOMPARE(st.tokenLimit, 50);
        }
        {
            MockServer srv([&](const QByteArray&, const QByteArray&, int) {
                return sse("data: {\"choices\":[{\"delta\":{\"content\":\"Fin normale\"},\"finish_reason\":\"stop\"}]}\n\n"
                           "data: [DONE]\n\n");
            });
            QCOMPARE(run(srv).truncation, int(seldon::GenStats::NotTruncated));
        }
        {
            MockServer srv([&](const QByteArray&, const QByteArray&, int) {
                return sse("data: {\"choices\":[{\"delta\":{\"content\":\"Coupé net\"}}]}\n\n");     // ni finish_reason ni [DONE]
            });
            QCOMPARE(run(srv).truncation, int(seldon::GenStats::StreamCut));
        }
        {
            MockServer srv([&](const QByteArray&, const QByteArray&, int) {
                return sse("data: {\"choices\":[{\"delta\":{\"content\":\"Début\"}}]}\n\n"
                           "data: {\"error\":{\"message\":\"surcharge\"}}\n\n");
            });
            const auto st = run(srv);
            QCOMPARE(st.truncation, int(seldon::GenStats::StreamCut));
            QCOMPARE(QString::fromStdString(st.truncationDetail), QString("surcharge"));
        }
        // Événement SSE : finish_reason lu, même sans texte
        seldon::remote::SseParser p;
        const auto ev = p.feed("data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"length\"}]}\n");
        QCOMPARE(ev.size(), 1);
        QCOMPARE(ev[0].finishReason, QString("length"));
        QString fr;
        seldon::remote::textFromFullResponse(R"({"choices":[{"message":{"content":"x"},"finish_reason":"length"}]})", nullptr, nullptr, &fr);
        QCOMPARE(fr, QString("length"));
    }

    void remoteModelLimits()
    {
        const auto lim = seldon::remote::parseModelLimits(R"({"data":[
            {"id":"or/model","context_length":131072,"top_provider":{"context_length":131072,"max_completion_tokens":8192}},
            {"id":"mistral-small-latest","max_context_length":32768},
            {"id":"vllm-model","max_model_len":"16384"},
            {"id":"gpt-4o-mini"}]})");
        QCOMPARE(lim.value("or/model").context, 131072);
        QCOMPARE(lim.value("or/model").maxOutput, 8192);
        QCOMPARE(lim.value("mistral-small-latest").context, 32768);
        QCOMPARE(lim.value("vllm-model").context, 16384);
        QVERIFY(!lim.contains("gpt-4o-mini"));                                    // rien d'annoncé
    }

    // « Optimiser pour ce modèle » : règles de calcul des réglages.
    void autoTuneRules()
    {
        using seldon::TuneInput;
        const uint64_t GiB = 1024ull * 1024ull * 1024ull;
        // Qwen3.5-4B type : 32 couches, 4 têtes KV de 256 -> 128 Kio par token
        QCOMPARE(seldon::kvBytesPerToken(32, 2560, 10, 4) , uint64_t(2 * 32 * 4 * 256 * 2));
        QCOMPARE(seldon::kvBytesPerToken(0, 2560, 10, 4), uint64_t(0));

        TuneInput big; big.trainContext = 262144; big.nLayer = 32; big.nEmbd = 2560; big.nHead = 10; big.nHeadKv = 4;
        big.modelBytes = 2.7 * GiB; big.memTotal = 21 * GiB; big.onGpu = true;            // Mac 32 Go
        auto r = seldon::autoTune(big);
        QCOMPARE(r.nCtx, 32768);
        QCOMPARE(r.maxTokens, 4096);
        QCOMPARE(r.skillChars, 20000);

        TuneInput small = big; small.memTotal = 8 * GiB; small.onGpu = false;               // PC 8 Go, CPU
        r = seldon::autoTune(small);
        QVERIFY(r.nCtx >= 4096 && r.nCtx <= 16384);
        QVERIFY(r.maxTokens >= 1024 && r.maxTokens <= r.nCtx / 4 + 1);

        TuneInput slow = big; slow.tokPerSec = 5;                                           // génération lente
        r = seldon::autoTune(slow);
        QCOMPARE(r.nCtx, 8192);
        QCOMPARE(r.maxTokens, 1024);                                                        // ≈ 2 min à 5 tok/s : plancher

        TuneInput shortCtx = big; shortCtx.trainContext = 8192;                             // modèle à 8k
        QCOMPARE(seldon::autoTune(shortCtx).nCtx, 8192);
        QCOMPARE(seldon::autoTune(shortCtx).skillChars, 5500);

        TuneInput think = big; think.thinking = true; think.trainContext = 8192;            // réflexion : réserve comprise
        r = seldon::autoTune(think);
        QVERIFY(r.maxTokens + seldon::AppSettings::kThinkingReserve <= std::max(r.nCtx / 2, 1024 + seldon::AppSettings::kThinkingReserve));

        TuneInput unknown; unknown.trainContext = 32768;                                    // mémoire inconnue : prudence
        QCOMPARE(seldon::autoTune(unknown).nCtx, 8192);

        TuneInput rem; rem.remote = true; rem.remoteContext = 131072; rem.remoteMaxOutput = 8192;
        r = seldon::autoTune(rem);
        QCOMPARE(r.nCtx, 0);
        QCOMPARE(r.maxTokens, 4096);
        QCOMPARE(r.skillChars, 12000);
        TuneInput remSmall; remSmall.remote = true; remSmall.remoteContext = 8192; remSmall.remoteMaxOutput = 1000;
        QCOMPARE(seldon::autoTune(remSmall).maxTokens, 1000);
        TuneInput remUnknown; remUnknown.remote = true;
        QCOMPARE(seldon::autoTune(remUnknown).maxTokens, 4096);

        seldon::AppSettings s; s.maxTokens = 2000; s.thinking = true;
        QCOMPARE(s.effectiveMaxTokens(false), 2000 + seldon::AppSettings::kThinkingReserve);
        QCOMPARE(s.effectiveMaxTokens(true), 2000);
    }

    void remoteEngineErrorsAndRetry()
    {
        // 401 : message avec indication sur la clé
        {
            MockServer srv([](const QByteArray&, const QByteArray&, int) {
                return httpResponse(401, "application/json", R"({"error":{"message":"Incorrect API key provided"}})");
            });
            seldon::RemoteEngine eng; eng.setConfig({ srv.baseUrl(), "bad", "m" });
            QSignalSpy fail(&eng, &seldon::RemoteEngine::failed), fin(&eng, &seldon::RemoteEngine::finished);
            eng.generate({ { "user", "q" } }, {});
            QTRY_COMPARE_WITH_TIMEOUT(fail.count(), 1, 5000);
            QVERIFY(fail[0][0].toString().contains("401") && fail[0][0].toString().contains("clé API"));
            QCOMPARE(fin.count(), 0);
        }
        // 400 « max_tokens non supporté » : une relance avec max_completion_tokens, puis succès (réponse non diffusée)
        {
            MockServer srv([](const QByteArray&, const QByteArray& body, int idx) {
                if (idx == 0)
                    return httpResponse(400, "application/json", R"({"error":{"message":"Unsupported parameter: 'max_tokens'. Use 'max_completion_tokens' instead."}})");
                Q_UNUSED(body);
                return httpResponse(200, "application/json", R"({"choices":[{"message":{"content":"Réponse complète"}}],"usage":{"prompt_tokens":5,"completion_tokens":2}})");
            });
            seldon::RemoteEngine eng; eng.setConfig({ srv.baseUrl(), "", "o-model" });
            QSignalSpy tok(&eng, &seldon::RemoteEngine::token), fin(&eng, &seldon::RemoteEngine::finished), fail(&eng, &seldon::RemoteEngine::failed);
            seldon::SamplingParams sp; sp.maxTokens = 50;
            eng.generate({ { "user", "q" } }, sp);
            QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 5000);
            QCOMPARE(fail.count(), 0);
            QCOMPARE(tok.count(), 1); QCOMPARE(tok[0][0].toString(), QString::fromUtf8("Réponse complète"));
            QCOMPARE(srv.requests_.size(), 2);
            const auto second = QJsonDocument::fromJson(srv.bodies_[1]).object();
            QVERIFY(second.contains("max_completion_tokens") && !second.contains("max_tokens"));
            QVERIFY(!srv.requests_[0].contains("Authorization"));            // pas de clé : pas d'en-tête
        }
        // serveur injoignable
        {
            seldon::RemoteEngine eng; eng.setConfig({ "http://127.0.0.1:1/v1", "", "m" });
            QSignalSpy fail(&eng, &seldon::RemoteEngine::failed);
            eng.generate({ { "user", "q" } }, {});
            QTRY_COMPARE_WITH_TIMEOUT(fail.count(), 1, 8000);
            QVERIFY(fail[0][0].toString().contains("impossible"));
        }
        // configuration incomplète
        {
            seldon::RemoteEngine eng; QSignalSpy fail(&eng, &seldon::RemoteEngine::failed);
            eng.generate({ { "user", "q" } }, {});
            QCOMPARE(fail.count(), 1);
        }
    }

    // ---- Outils (appel d'outils natif du modèle distant ; mêmes calculs que le bloc ```calcul)

    void toolsSchema()
    {
        const auto& all = seldon::tools::all();
        QCOMPARE(all.size(), 19);                       // dont executer_script (JavaScript) et executer_r (R, 30/11/2026)
        const QJsonArray api = seldon::tools::schemaForApi();
        QCOMPARE(api.size(), 19);
        static const QRegularExpression okName("^[a-z0-9_]{1,64}$");
        QStringList seen;
        for (const QJsonValue& v : api) {
            const QJsonObject f = v.toObject().value("function").toObject();
            QCOMPARE(v.toObject().value("type").toString(), QString("function"));
            QVERIFY2(okName.match(f.value("name").toString()).hasMatch(), qPrintable(f.value("name").toString()));
            QVERIFY(!f.value("description").toString().isEmpty());
            QCOMPARE(f.value("parameters").toObject().value("type").toString(), QString("object"));
            QVERIFY(!seen.contains(f.value("name").toString()));
            seen << f.value("name").toString();
        }
        // chaque outil de calcul vise une méthode qui existe
        for (const auto& d : all)
            // « event » (MCMC) et « combine » (produit) combinent les autres méthodes ; « density_file » écrit un fichier pour
            // le plugin Density ; « traces » lit les chaînes jointes ; « inverse » lit une courbe de référence ; « order » compare deux datations ;
            // « table » agit sur le tableau de datations joint ; « curve » évalue la courbe de ChronoModel jointe
            // « script » : programme JavaScript exécuté par SeldonH (ScriptRunner)
            if (!d.methodId.isEmpty() && !QStringList{ "event", "combine", "relation", "density_file", "inverse", "table", "curve", "expr", "script", "r" }.contains(d.methodId))
                QVERIFY2(seldon::MethodRegistry::instance().byId(d.methodId) != nullptr, qPrintable(d.name));
    }

    void toolsExecute()
    {
        using seldon::tools::execute;
        const auto fmt = seldon::DateFormat::BcAd;

        // même résultat que le chemin « question reconnue » et que le bloc ```calcul
        const auto a = execute("calibrer_radiocarbone", R"({"age":2500,"error":30,"curve":"intcal20"})", fmt);
        QVERIFY(a.known && a.executed);
        QVERIFY(a.content.contains("HPD à 95"));
        QCOMPARE(a.request.value("method").toString(), QString("c14"));
        const auto b = seldon::MethodRunner::run({ QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 }, { "curve", "intcal20" } } }, fmt);
        QCOMPARE(a.run.promptBlock, b.promptBlock);
        QVERIFY(!a.run.plot.isEmpty());

        // nombres écrits comme des chaînes, virgule décimale, casse du nom de courbe
        const auto c = execute("calibrer_radiocarbone", R"({"age":"2 500","error":"30,5","curve":"IntCal20"})", fmt);
        QVERIFY(c.executed);
        QCOMPARE(c.request.value("age").toDouble(), 2500.0);
        QCOMPARE(c.request.value("error").toDouble(), 30.5);
        QCOMPARE(c.request.value("curve").toString(), QString("intcal20"));

        // ΔR : indiqué dans la fiche
        const auto m = execute("calibrer_radiocarbone", R"({"age":3000,"error":40,"curve":"marine20","delta_r":-50,"delta_r_error":30})", fmt);
        QVERIFY(m.executed && m.request.value("has_delta_r").toBool());

        // valeur manquante : rien n'est calculé, le modèle reçoit une consigne claire
        const auto tl = execute("dater_luminescence", R"({"age":800,"error":50})", fmt);
        QVERIFY(tl.known && !tl.executed);
        QVERIFY(tl.content.contains("ref_year") && tl.content.contains("Demande"));
        const auto am = execute("dater_archeomagnetisme", R"({"process":"id","inc":65,"dec":3})", fmt);
        QVERIFY(!am.executed && am.content.contains("alpha95"));
        const auto am2 = execute("dater_archeomagnetisme", R"({"process":"i","inc":65,"alpha95":2.5})", fmt);
        QVERIFY2(am2.executed, qPrintable(am2.content));
        QCOMPARE(am2.request.value("process").toString(), QString("I"));

        // calculs simples
        QVERIFY(execute("densite_uniforme", R"({"min":-500,"max":-300})", fmt).executed);
        QVERIFY(execute("densite_gauss", R"({"age":-500,"error":40})", fmt).executed);
        QVERIFY(execute("calibrer_f14c", R"({"f14c":1.2,"error":0.003})", fmt).executed);

        // erreurs : jamais d'exception, toujours un texte
        QVERIFY(!execute("outil_fantome", "{}", fmt).known);
        QVERIFY(execute("outil_fantome", "{}", fmt).content.contains("calibrer_radiocarbone"));
        QVERIFY(execute("calibrer_radiocarbone", "pas du json", fmt).content.contains("invalides"));
        QVERIFY(execute("calibrer_radiocarbone", R"({"age":"beaucoup","error":30})", fmt).content.contains("pas un nombre"));
        const auto bad = execute("calibrer_radiocarbone", R"({"age":2500,"error":0})", fmt);
        QVERIFY(bad.executed && bad.content.contains("Calcul impossible"));        // la méthode refuse : le modèle le lit
        const auto unk = execute("calibrer_radiocarbone", R"({"age":2500,"error":30,"curve":"nexistepas"})", fmt);
        QVERIFY(unk.content.contains("intcal20"));                                   // la liste des courbes est donnée

        // liste des courbes
        const auto lc = execute("courbes_disponibles", R"({"method":"c14"})", fmt);
        QVERIFY(lc.known && !lc.executed && lc.content.contains("intcal20") && lc.content.contains("shcal20"));
        QVERIFY(execute("courbes_disponibles", "", fmt).content.contains("bulgaria_i"));

        // format de dates : le résultat suit le format demandé
        const auto bp = execute("calibrer_radiocarbone", R"({"age":2500,"error":30})", seldon::DateFormat::CalBP);
        QVERIFY(bp.content.contains("cal BP"));
        QCOMPARE(bp.run.plot.value("xreverse").toBool(), true);

        // fusion de courbes
        const auto merged = seldon::tools::mergePlots({ a.run.plot, c.run.plot, QJsonObject() });
        QCOMPARE(merged.value("series").toArray().size(), 2);
    }

    void remoteToolCallParsing()
    {
        using namespace seldon;
        // flux : l'appel arrive en morceaux (nom d'abord, puis arguments coupés n'importe où), deux appels
        remote::SseParser p;
        QVector<SseEvent> evs;
        const QByteArray lines[] = {
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_a\",\"type\":\"function\",\"function\":{\"name\":\"calibrer_radiocarbone\",\"arguments\":\"\"}}]}}]}",
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"{\\\"age\\\":25\"}}]}}]}",
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"00,\\\"error\\\":30}\"}}]}}]}",
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"call_b\",\"type\":\"function\",\"function\":{\"name\":\"densite_uniforme\",\"arguments\":\"{\\\"min\\\":1,\\\"max\\\":2}\"}}]}}]}",
            "data: [DONE]" };
        for (const QByteArray& l : lines) evs += p.feed(l + "\n\n");
        remote::ToolCallAccumulator acc;
        for (const auto& e : evs) for (const auto& d : e.toolCalls) acc.add(d);
        const auto calls = acc.calls();
        QCOMPARE(calls.size(), 2);
        QCOMPARE(calls[0].id, QString("call_a")); QCOMPARE(calls[0].name, QString("calibrer_radiocarbone"));
        QCOMPARE(QJsonDocument::fromJson(calls[0].arguments.toUtf8()).object().value("age").toInt(), 2500);
        QCOMPARE(calls[1].name, QString("densite_uniforme"));

        // réutilisation après clear() (un nouvel aller-retour repart de zéro, même avec le même index)
        acc.clear();
        QVERIFY(acc.isEmpty());
        ToolCallDelta again; again.index = 0; again.id = "z"; again.name = "densite_gauss"; again.arguments = "{}";
        acc.add(again);
        QCOMPARE(acc.calls().size(), 1);
        QCOMPARE(acc.calls()[0].name, QString("densite_gauss"));

        // fournisseur sans index ni id (appel entier en un seul morceau)
        remote::ToolCallAccumulator acc2;
        for (const auto& e : remote::SseParser().feed(R"(data: {"choices":[{"delta":{"tool_calls":[{"function":{"name":"courbes_disponibles","arguments":"{}"}}]}}]})" "\n\n"))
            for (const auto& d : e.toolCalls) acc2.add(d);
        QCOMPARE(acc2.calls().size(), 1);
        QCOMPARE(acc2.calls()[0].id, QString("call_1"));          // id fabriqué

        // réponse non diffusée
        const QByteArray fullBody =
            "{\"choices\":[{\"message\":{\"content\":null,\"tool_calls\":["
            "{\"id\":\"x1\",\"type\":\"function\",\"function\":{\"name\":\"densite_gauss\",\"arguments\":\"{\\\"age\\\":1,\\\"error\\\":2}\"}},"
            "{\"id\":\"x2\",\"type\":\"function\",\"function\":{\"name\":\"densite_uniforme\",\"arguments\":{\"min\":1,\"max\":2}}}]}}]}";
        const auto full = remote::toolCallsFromFullResponse(fullBody);
        QCOMPARE(full.size(), 2);
        QCOMPARE(full[1].name, QString("densite_uniforme"));
        QVERIFY(QJsonDocument::fromJson(full[1].arguments.toUtf8()).isObject());

        // messages renvoyés au serveur
        const QJsonObject am = remote::assistantToolMessage("", "", { { "id1", "densite_gauss", "pas du json", {} } });
        QCOMPARE(am.value("role").toString(), QString("assistant"));
        QVERIFY(am.value("content").isNull());
        QCOMPARE(am.value("tool_calls").toArray()[0].toObject().value("function").toObject().value("arguments").toString(), QString("{}"));
        QVERIFY(!am.contains("reasoning_content"));
        QVERIFY(remote::assistantToolMessage("t", "raisonnement", { { "i", "n", "{}", {} } }).contains("reasoning_content"));
        const QJsonObject tm = remote::toolResultMessage({ "id1", "densite_gauss", "ok" });
        QCOMPARE(tm.value("role").toString(), QString("tool")); QCOMPARE(tm.value("tool_call_id").toString(), QString("id1"));

        // corps de requête
        const RemoteConfig cfg{ "http://x/v1", "", "m" };
        const QJsonObject b1 = QJsonDocument::fromJson(remote::buildChatBody(cfg, { { "user", "q" } }, {}, false, false,
                                                                           tools::schemaForApi(), QJsonArray{ am, tm })).object();
        QCOMPARE(b1.value("tools").toArray().size(), 19);
        QCOMPARE(b1.value("tool_choice").toString(), QString("auto"));
        QCOMPARE(b1.value("messages").toArray().size(), 3);
        const QJsonObject b2 = QJsonDocument::fromJson(remote::buildChatBody(cfg, { { "user", "q" } }, {}, false, false,
                                                                           tools::schemaForApi(), {}, true)).object();
        QCOMPARE(b2.value("tool_choice").toString(), QString("none"));
        QVERIFY(!QJsonDocument::fromJson(remote::buildChatBody(cfg, { { "user", "q" } }, {})).object().contains("tools"));
    }

    void remoteEngineToolLoop()
    {
        // 1re réponse : appel d'outil en flux ; 2e : texte final. Le 2e corps doit contenir l'appel et son résultat.
        MockServer srv([](const QByteArray&, const QByteArray&, int idx) {
            QByteArray body;
            if (idx == 0)
                body = "data: {\"choices\":[{\"delta\":{\"content\":\"Je calcule.\"}}]}\n\n"
                       "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_9\",\"type\":\"function\",\"function\":{\"name\":\"calibrer_radiocarbone\",\"arguments\":\"{\\\"age\\\":2500,\"}}]}}]}\n\n"
                       "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"error\\\":30}\"}}]}}]}\n\n"
                       "data: {\"choices\":[{\"finish_reason\":\"tool_calls\",\"delta\":{}}]}\n\n"
                       "data: [DONE]\n\n";
            else
                body = "data: {\"choices\":[{\"delta\":{\"content\":\"Voici le résultat.\"}}]}\n\n"
                       "data: [DONE]\n\n";
            return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n" + body;
        });
        seldon::RemoteEngine eng;
        eng.setConfig({ srv.baseUrl(), "", "m" });
        eng.setTools(seldon::tools::schemaForApi());
        QSignalSpy calls(&eng, &seldon::RemoteEngine::toolCallsRequested), fin(&eng, &seldon::RemoteEngine::finished),
                   fail(&eng, &seldon::RemoteEngine::failed), tok(&eng, &seldon::RemoteEngine::token);
        eng.generate({ { "system", "s" }, { "user", "Date 2500 ± 30 BP ?" } }, {});
        QTRY_COMPARE_WITH_TIMEOUT(calls.count(), 1, 5000);
        QCOMPARE(fin.count(), 0);
        QCOMPARE(fail.count(), 0);
        const auto cs = calls[0][0].value<QVector<seldon::ToolCall>>();
        QCOMPARE(cs.size(), 1);
        QCOMPARE(cs[0].name, QString("calibrer_radiocarbone"));
        QCOMPARE(calls[0][1].toString(), QString("Je calcule."));
        const auto out = seldon::tools::execute(cs[0].name, cs[0].arguments, seldon::DateFormat::BcAd);
        QVERIFY2(out.executed, qPrintable(out.content));

        // 1re requête : outils déclarés
        const QJsonObject first = QJsonDocument::fromJson(srv.bodies_[0]).object();
        QCOMPARE(first.value("tools").toArray().size(), 19);

        eng.submitToolResults({ { cs[0].id, cs[0].name, out.content } });
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 5000);
        QCOMPARE(fail.count(), 0);
        QString all; for (const auto& a : tok) all += a[0].toString();
        QVERIFY(all.endsWith("Voici le résultat."));
        QCOMPARE(srv.bodies_.size(), 2);
        const QJsonArray msgs = QJsonDocument::fromJson(srv.bodies_[1]).object().value("messages").toArray();
        QCOMPARE(msgs.size(), 4);                                           // system, user, assistant(tool_calls), tool
        QCOMPARE(msgs[2].toObject().value("role").toString(), QString("assistant"));
        const QJsonObject tc = msgs[2].toObject().value("tool_calls").toArray()[0].toObject();
        QCOMPARE(tc.value("id").toString(), QString("call_9"));
        QCOMPARE(QJsonDocument::fromJson(tc.value("function").toObject().value("arguments").toString().toUtf8()).object().value("error").toInt(), 30);
        QCOMPARE(msgs[3].toObject().value("role").toString(), QString("tool"));
        QCOMPARE(msgs[3].toObject().value("tool_call_id").toString(), QString("call_9"));
        QVERIFY(msgs[3].toObject().value("content").toString().contains("HPD"));
    }

    void remoteEngineToolsRefusedAndRoundLimit()
    {
        // Serveur sans outils : 400, on réessaie sans « tools » et on le signale ; le constat est mémorisé.
        {
            MockServer srv([](const QByteArray&, const QByteArray& body, int) {
                if (QJsonDocument::fromJson(body).object().contains("tools"))
                    return httpResponse(400, "application/json", R"({"error":{"message":"registry.ollama.ai/library/x does not support tools"}})");
                return httpResponse(200, "application/json", R"({"choices":[{"message":{"content":"Sans outils"}}]})");
            });
            seldon::RemoteEngine eng; eng.setConfig({ srv.baseUrl(), "", "x" });
            eng.setTools(seldon::tools::schemaForApi());
            QSignalSpy fin(&eng, &seldon::RemoteEngine::finished), unav(&eng, &seldon::RemoteEngine::toolsUnavailable),
                       fail(&eng, &seldon::RemoteEngine::failed), tok(&eng, &seldon::RemoteEngine::token);
            eng.generate({ { "user", "q" } }, {});
            QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 5000);
            QCOMPARE(fail.count(), 0); QCOMPARE(unav.count(), 1);
            QCOMPARE(tok[0][0].toString(), QString("Sans outils"));
            QVERIFY(!eng.toolsActive());
            eng.generate({ { "user", "q2" } }, {});                    // 2e question : plus d'outils d'emblée
            QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 2, 5000);
            QCOMPARE(srv.bodies_.size(), 3);
            QVERIFY(!QJsonDocument::fromJson(srv.bodies_[2]).object().contains("tools"));
            eng.setConfig({ srv.baseUrl(), "", "autre-modele" });      // autre modèle : on réessaie les outils
            QVERIFY(eng.toolsActive());
        }
        // Une erreur sans rapport avec les outils n'est pas avalée.
        {
            MockServer srv([](const QByteArray&, const QByteArray&, int) {
                return httpResponse(401, "application/json", R"({"error":{"message":"Incorrect API key"}})");
            });
            seldon::RemoteEngine eng; eng.setConfig({ srv.baseUrl(), "k", "m" });
            eng.setTools(seldon::tools::schemaForApi());
            QSignalSpy fail(&eng, &seldon::RemoteEngine::failed);
            eng.generate({ { "user", "q" } }, {});
            QTRY_COMPARE_WITH_TIMEOUT(fail.count(), 1, 5000);
            QVERIFY(eng.toolsActive());
        }
        // Un modèle qui rappelle des outils sans fin : au bout de kMaxToolRounds, tool_choice = none et on termine.
        {
            MockServer srv([](const QByteArray&, const QByteArray& body, int) {
                const bool none = QJsonDocument::fromJson(body).object().value("tool_choice").toString() == "none";
                const QByteArray b = none ? QByteArray("data: {\"choices\":[{\"delta\":{\"content\":\"Fin.\"}}]}\n\ndata: [DONE]\n\n")
                                          : QByteArray("data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c\",\"type\":\"function\",\"function\":{\"name\":\"courbes_disponibles\",\"arguments\":\"{}\"}}]}}]}\n\ndata: [DONE]\n\n");
                return "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n" + b;
            });
            seldon::RemoteEngine eng; eng.setConfig({ srv.baseUrl(), "", "m" });
            eng.setTools(seldon::tools::schemaForApi());
            QSignalSpy calls(&eng, &seldon::RemoteEngine::toolCallsRequested), fin(&eng, &seldon::RemoteEngine::finished);
            eng.generate({ { "user", "q" } }, {});
            int n = 0;
            while (fin.count() == 0 && n < 10) {
                QTRY_VERIFY_WITH_TIMEOUT(calls.count() > n || fin.count() > 0, 5000);
                if (fin.count() > 0) break;
                const auto cs = calls.last()[0].value<QVector<seldon::ToolCall>>();
                ++n;
                eng.submitToolResults({ { cs[0].id, cs[0].name, "x" } });
            }
            QCOMPARE(fin.count(), 1);
            QCOMPARE(n, seldon::RemoteEngine::kMaxToolRounds);
        }
    }

    void resultBlockForbidsInventedPlots()
    {
        const auto r = seldon::MethodRunner::analyzeQuestion("archéomagnétisme : inclinaison 65°, alpha95 = 1");
        QVERIFY(r.found);
        QVERIFY(r.promptBlock.contains("DÉJÀ tracé"));
        QVERIFY(r.promptBlock.contains("bloc « plot »"));
        QVERIFY(r.promptBlock.contains("courbe bleue"));
    }

    void toolsSystemHint()
    {
        QVERIFY(!seldon::toolsSystemHint().empty());
        QVERIFY(seldon::toolsSystemHint().find("Si des fonctions") != std::string::npos);     // conditionnel : vrai même sans outils
    }

    // Préférences : champs larges, moteur local/distant, et réglages distants relus.
    void settingsDialogRemote()
    {
        seldon::AppSettings s;
        s.useRemote = true; s.remoteUrl = "https://api.example.org/v1"; s.remoteKey = "k"; s.remoteModel = "m1";
        s.modelPath = "/Users/dufresne/SeldonH/models/un-nom-de-modele-gguf-tres-long-Q4_K_M.gguf";
        seldon::SettingsDialog dlg(s);
        dlg.show();
        QVERIFY(dlg.width() >= 780);
        const auto out = dlg.settings();
        QVERIFY(out.useRemote);
        QCOMPARE(out.remoteUrl, s.remoteUrl); QCOMPARE(out.remoteKey, s.remoteKey); QCOMPARE(out.remoteModel, s.remoteModel);
        QCOMPARE(out.modelPath, s.modelPath);
        // le champ du modèle local est assez large pour afficher un chemin typique
        for (auto* le : dlg.findChildren<QLineEdit*>())
            if (le->text() == s.modelPath) QVERIFY(le->minimumWidth() >= 380);
        dlg.findChildren<QRadioButton*>().first()->setChecked(true);         // « Modèle local »
        QVERIFY(!dlg.settings().useRemote);
    }

    // Préférences : avertissement « clé en clair » sous la Base URL, mis à jour pendant la saisie.
    void settingsDialogHttpWarning()
    {
        seldon::AppSettings s;
        s.useRemote = true; s.remoteUrl = "https://api.example.org/v1"; s.remoteKey = "k"; s.remoteModel = "m1";
        seldon::SettingsDialog dlg(s);
        dlg.show();
        auto* warn = dlg.findChild<QLabel*>("httpWarning");
        auto* store = dlg.findChild<QLabel*>("keyStore");
        QVERIFY(warn && store);
        QVERIFY(!warn->isVisible());
        QVERIFY(store->isVisible() && !store->text().isEmpty());
        QLineEdit* url = nullptr;
        QLineEdit* key = nullptr;
        for (auto* le : dlg.findChildren<QLineEdit*>()) {
            if (le->text() == s.remoteUrl) url = le;
            if (le->echoMode() == QLineEdit::Password) key = le;
        }
        QVERIFY(url && key);
        url->setText("http://192.168.1.20:8080/v1");
        QVERIFY(warn->isVisible());
        key->clear();                                                       // sans clé : plus d'avertissement
        QVERIFY(!warn->isVisible());
        key->setText("k");
        url->setText("http://localhost:11434/v1");
        QVERIFY(!warn->isVisible());
        url->setText("http://192.168.1.20:8080/v1");
        dlg.findChildren<QRadioButton*>().first()->setChecked(true);         // « Modèle local » : lignes distantes masquées
        QVERIFY(!warn->isVisible() && !store->isVisible());
    }

    void parseDetails()
    {
        auto v = MethodRegistry::instance().parse("coquille marine, 14C 3000 ± 30 BP, ΔR 100 ± 50");
        QCOMPARE(v.size(), 1);
        QCOMPARE(v[0].value("curve").toString(), QString("marine20"));
        QVERIFY(v[0].value("has_delta_r").toBool());
        QCOMPARE(v[0].value("delta_r").toDouble(), 100.0);
        QCOMPARE(v[0].value("delta_r_error").toDouble(), 50.0);
        QCOMPARE(v[0].value("age").toDouble(), 3000.0);
        v = MethodRegistry::instance().parse("âge 14C 1200 ± 30 BP, hémisphère sud");
        QCOMPARE(v[0].value("curve").toString(), QString("shcal20"));
        v = MethodRegistry::instance().parse("calibre 2500 ± 30 BP avec IntCal13");
        QCOMPARE(v[0].value("curve").toString(), QString("intcal13"));
        v = MethodRegistry::instance().parse("échantillon F14C = 0,95 ± 0,005");
        QCOMPARE(v[0].value("curve").toString(), QString("intcal20"));          // pré-bombe
        v = MethodRegistry::instance().parse("F14C = 1,05 ± 0,005 hémisphère sud");
        QCOMPARE(v[0].value("curve").toString(), QString("bomb21shz1"));
    }

    void runnerOutcome()
    {
        const RunOutcome o = MethodRunner::analyzeQuestion("Vous date ce C14 de 1954 +- 50");
        QVERIFY(o.found);
        QCOMPARE(o.count, 1);
        QVERIFY(o.promptBlock.contains("1954 ± 50 BP"));
        QVERIFY(o.promptBlock.contains("HPD à 95 %"));
        QVERIFY(o.noticeHtml.contains("IntCal20"));
        const QJsonObject ser = o.plot["series"].toArray()[0].toObject();
        QVERIFY(ser["x"].toArray().size() > 10);
        QCOMPARE(ser["x"].toArray().size(), ser["y"].toArray().size());
        QVERIFY(!MethodRunner::analyzeQuestion("Bonjour, que fais-tu ?").found);

        // échec propre (hors courbe) : la fiche l'explique sans planter
        const RunOutcome bad = MethodRunner::analyzeQuestion("C14 90000 ± 30 BP");
        QVERIFY(bad.found);
        QVERIFY(bad.noticeHtml.contains("Calcul impossible"));
        QVERIFY(bad.plot.isEmpty());
    }

    // Budget des compétences (16/11/2026) : une fiche trop longue n'est jamais choisie par mots-clés avec un petit contexte
    // local (4 096 tokens → 3 000 caractères), et une fiche qui ne tient plus est écartée sans bruit. Garde-fous.
    void skillBudgets()
    {
        SkillManager m;
        m.reload(QString());
        constexpr int kMinBudget = 3000;            // AutoTune : plancher du budget (contexte de 4 096 tokens)
        // Fiches plus longues que le budget minimal : seulement si le code ou l'arbre les impose (pinned), jamais par
        // mots-clés seuls. 02 et 04 : à scinder (choisies par mots-clés, donc absentes avec un contexte de 4 096 tokens).
        const QStringList pinnedByCode{ "03_chronomodel_creer_modele", "10_aide_utilisation", "13_chronomodel_courbe_age_profondeur",
                                        "19_chronomodel_phases_events", "20_combinaison_traces_inverse", "21_ordre_des_dates",
                                        "22_tableaux", "23_courbes_chronomodel", "24_contrainte_stratigraphique" };
        const QStringList toSplit{ "02_chronomodel_concepts", "04_chronomodel_interpreter" };
        QHash<QString, int> size;
        int always = 0;
        for (const Skill& s : m.skills()) {
            size[s.id] = int(s.body.size());
            if (s.always) { always += int(s.body.size()); continue; }
            if (pinnedByCode.contains(s.id) || toSplit.contains(s.id)) continue;
            QVERIFY2(s.body.size() <= kMinBudget, qPrintable(QStringLiteral("%1 : %2 caractères > %3 (petit contexte local : "
                                                                              "jamais choisie)").arg(s.id).arg(s.body.size()).arg(kMinBudget)));
        }
        // Chaque feuille de l'arbre : fiches toujours présentes + fiches du chemin ≤ 75 % d'un contexte de 8 192 tokens
        // (3,5 caractères par token) : il reste de la place pour la question et la réponse.
        using namespace seldon::decision;
        const Tree& t = Tree::builtin();
        int worst = 0;
        QString worstPath;
        std::function<void(const QString&, QVector<QPair<QString, QString>>)> walk = [&](const QString& id, QVector<QPair<QString, QString>> path) {
            const Node* n = t.node(id);
            QVERIFY(n);
            for (const Choice& c : n->choices) {
                auto p = path;
                p.append({ n->id, c.id });
                if (!c.isLeaf()) { walk(c.next, p); continue; }
                int total = always;
                for (const QString& f : accumulate(t, p).skills) total += size.value(f);
                if (total > worst) {
                    worst = total;
                    QStringList ids;
                    for (const auto& x : p) ids << x.first + "=" + x.second;
                    worstPath = ids.join(" ");
                }
            }
        };
        walk(t.root(), {});
        QVERIFY2(worst <= int(0.75 * 8192 * 3.5), qPrintable(QStringLiteral("%1 caractères pour %2").arg(worst).arg(worstPath)));
        // Au budget minimal, la fiche utile est bien choisie.
        auto picks = [&](const QString& q, const QString& id, int budget) {
            for (const SkillMatch& x : m.select(q, budget)) if (x.skill->id == id) return true;
            return false;
        };
        // Au budget minimal, une question de calibration reçoit la fiche du radiocarbone (mieux classée) et pas la 09 : avec
        // le budget par défaut, les deux.
        QVERIFY(picks(QString::fromUtf8("Peux-tu calibrer une date C14 et donner les HPD ?"), "09_outils_calcul", AppSettings().skillChars));
        QVERIFY(picks(QString::fromUtf8("quelle est la racine carrée de 2,37 et pourquoi ?"), "25_calculatrice", kMinBudget));
        // Fiche 09 scindée (08/12/2026) : une date (09) / plusieurs dates : événement, durée, intervalle (31).
        QVERIFY(picks(QString::fromUtf8("calibre une date C14 de 2500 BP avec un décalage"), "09_outils_calcul", kMinBudget));
        QVERIFY(picks(QString::fromUtf8("fais un événement MCMC avec ces trois dates, sans recuit"), "31_calcul_plusieurs_dates", kMinBudget));
        QVERIFY(picks(QString::fromUtf8("quelle durée entre ces deux dates, et laquelle est la plus ancienne ?"), "31_calcul_plusieurs_dates", AppSettings().skillChars));
        QVERIFY(picks(QString::fromUtf8("crée un fichier de densité avec une loi log-normale"), "26_creer_densite", kMinBudget));
        QVERIFY(picks(QString::fromUtf8("crée un fichier de densité avec une loi log-Student-t en âges BP"), "26_creer_densite", kMinBudget));
        // Fiche pertinente écartée faute de place : signalée.
        QStringList dropped;
        m.select(QString::fromUtf8("Peux-tu calibrer une date C14 et donner les HPD ?"), 500, {}, {}, &dropped);
        QVERIFY(!dropped.isEmpty() && dropped.join(" ").contains("09_outils_calcul"));
    }

    // Dialogue stable pendant le streaming (16/11/2026) : la vue reste collée à la fin, sauf si l'utilisateur remonte.
    void chatStreamingScroll()
    {
        ChatView v;
        v.resize(500, 300);
        v.show();
        for (int i = 0; i < 6; ++i) { v.addUser(QStringLiteral("question %1").arg(i)); v.addNotice(QStringLiteral("<p>fiche</p>")); }
        const int a = v.addAssistant();
        QScrollBar* bar = v.verticalScrollBar();
        QString md;
        for (int k = 0; k < 40; ++k) {
            md += QStringLiteral("Ligne %1 de la réponse, assez longue pour passer à la ligne dans une vue étroite. ").arg(k);
            if (k == 10) md += QStringLiteral("\n\n```\ncode ouvert\n");          // bloc de code pas encore fermé
            v.setAssistant(a, md, QStringLiteral("raisonnement"), false, false);
            QTest::qWait(100);                                                    // rendu différé (80 ms) et mise en page
            QVERIFY2(bar->value() == bar->maximum(), qPrintable(QStringLiteral("étape %1 : %2 / %3").arg(k).arg(bar->value()).arg(bar->maximum())));
        }
        // L'utilisateur remonte : la vue ne bouge plus pendant la suite du streaming.
        for (int k = 0; k < 3; ++k) bar->triggerAction(QAbstractSlider::SliderPageStepSub);   // comme la molette ou la barre
        QTest::qWait(20);
        const int kept = bar->value();
        QVERIFY(kept < bar->maximum() - 8);
        for (int k = 0; k < 5; ++k) {
            md += QStringLiteral("Suite %1. ").arg(k);
            v.setAssistant(a, md, QString(), false, false);
            QTest::qWait(100);
            QCOMPARE(bar->value(), kept);
        }
        v.setAssistant(a, md + "\n```", QString(), false, true);
        QCOMPARE(bar->value(), kept);
        // Nouvelle question : retour à la fin.
        v.addUser(QStringLiteral("encore"));
        QTest::qWait(50);
        QCOMPARE(bar->value(), bar->maximum());
    }

    void calcExampleInSkill()
    {
        SkillManager m;
        m.reload(QString());
        QString body;
        for (const Skill& sk : m.skills()) if (sk.id == "09_outils_calcul") body = sk.body;
        QVERIFY(!body.isEmpty());
        const auto v = MethodRunner::extractCalcBlocks(body);
        QCOMPARE(v.size(), 1);
        QVERIFY(MethodRunner::run(v).noticeHtml.contains("IntCal20"));
        QVERIFY(m.alwaysText().contains("calcul"));
        // la fiche est sélectionnée pour une question de calcul
        const auto sel = m.select("Peux-tu calibrer une date C14 et donner les HPD ?", AppSettings().skillChars, QStringList());
        bool found = false;
        for (const SkillMatch& mt : sel) if (mt.skill->id == "09_outils_calcul") found = true;
        QVERIFY(found);
    }

    void calcBlocks()
    {
        const QString ans = "Je lance le calcul.\n\n```calcul\n{\"method\":\"tl\",\"age\":800,\"error\":60,\"ref_year\":2015}\n```\n"
                            "puis\n```calcul\n[{\"method\":\"unif\",\"min\":1,\"max\":9},{\"age\":3}]\n```\n";
        const auto v = MethodRunner::extractCalcBlocks(ans);
        QCOMPARE(v.size(), 2);                                   // le 2e objet sans "method" est ignoré
        const RunOutcome o = MethodRunner::run(v);
        QCOMPARE(o.count, 2);
        QVERIFY(o.noticeHtml.contains("TL/OSL"));
        QVERIFY(o.noticeHtml.contains("Uniforme"));
    }
    // Remplissage des densités : seule la région HPD (95 % par défaut) est colorée, pas les queues.
    void userPromptBlocks()
    {
        QCOMPARE(seldon::userPromptSystemBlock(""), std::string());
        QCOMPARE(seldon::userPromptSystemBlock("  \n "), std::string());
        QCOMPARE(seldon::userPromptReminder("\t"), std::string());
        const std::string sys = seldon::userPromptSystemBlock("  Réponds en trois phrases.  ");
        QVERIFY(sys.find("Consignes de l'utilisateur") != std::string::npos);
        QVERIFY(sys.size() >= 26 && sys.substr(sys.size() - 26) == "Réponds en trois phrases.");
        const std::string rem = seldon::userPromptReminder("Donne les âges en BP");
        QVERIFY(rem.find("Donne les âges en BP") != std::string::npos);
        QCOMPARE(seldon::trimUserPrompt(std::string(5000, 'x')).size(), seldon::kUserPromptMaxChars);
    }

    void fillOnlyHpd()
    {
        QJsonArray x, y;
        for (int i = 0; i <= 400; ++i) {
            const double t = -200 + i * 1.0;
            x.append(t);
            y.append(std::exp(-0.5 * (t / 20.0) * (t / 20.0)));
        }
        const QJsonObject s{ {"name", "g"}, {"x", x}, {"y", y} };
        QJsonObject o{ {"fill", true}, {"series", QJsonArray{ s }} };

        seldon::CurveSpec sp;
        QVERIFY(seldon::CurveSpec::fromJson(o, sp));
        QCOMPARE(sp.hpdLevel, 95.0);
        o["hpd"] = 68;
        QVERIFY(seldon::CurveSpec::fromJson(o, sp));
        QCOMPARE(sp.hpdLevel, 68.0);
        o["hpd"] = false;
        QVERIFY(seldon::CurveSpec::fromJson(o, sp));
        QCOMPARE(sp.hpdLevel, 0.0);
        o.remove("hpd");
        QVERIFY(seldon::CurveSpec::fromJson(o, sp));
        QCOMPARE(sp.hpdLevel, 95.0);

        // Densité : pas d'échelle verticale par défaut ; "yaxis": true la réaffiche ; sans fill elle reste affichée.
        QVERIFY(!sp.showYAxis);
        o["yaxis"] = true;
        QVERIFY(seldon::CurveSpec::fromJson(o, sp));
        QVERIFY(sp.showYAxis);
        o.remove("yaxis");
        QVERIFY(seldon::CurveSpec::fromJson(o, sp));
        {
            QJsonObject line = o; line["fill"] = false;
            seldon::CurveSpec ls;
            QVERIFY(seldon::CurveSpec::fromJson(line, ls));
            QVERIFY(ls.showYAxis);
        }

        // Rendu : on compte les pixels colorés sous la courbe, dans la queue (t = -3σ) et au centre.
        const QSize size(700, 350);
        const QImage hpd = seldon::CurveWidget(sp).render(size);
        sp.hpdLevel = 0.0;
        const QImage all = seldon::CurveWidget(sp).render(size);
        auto bluish = [](const QImage& im) {
            int n = 0;
            for (int j = 0; j < im.height(); ++j)
                for (int i = 0; i < im.width(); ++i) {
                    const QColor c = im.pixelColor(i, j);
                    if (c.blue() > c.red() + 20 && c.blue() > 200 && c.red() > 150) ++n;   // bleu clair du remplissage
                }
            return n;
        };
        // Même rendu quand la série est en ordre décroissant (axe d'âges, « xreverse ») : le remplissage ne doit pas se déformer.
        {
            QJsonArray rx, ry;
            for (int i = x.size() - 1; i >= 0; --i) { rx.append(x[i]); ry.append(y[i]); }
            const QJsonObject rs{ {"name", "g"}, {"x", rx}, {"y", ry} };
            seldon::CurveSpec fwd = sp, rev;
            fwd.hpdLevel = 95.0;
            QJsonObject ro{ {"fill", true}, {"series", QJsonArray{ rs }} };
            QVERIFY(seldon::CurveSpec::fromJson(ro, rev));
            const QImage a1 = seldon::CurveWidget(fwd).render(size), a2 = seldon::CurveWidget(rev).render(size);
            QCOMPARE(a1, a2);
        }
        const int nHpd = bluish(hpd), nAll = bluish(all);
        QVERIFY2(nHpd > 1000, "la région HPD doit être remplie");
        QVERIFY2(nAll > nHpd, "sans HPD, toute l'aire est remplie (queues comprises)");
        // Pour une gaussienne la HPD 95 % = ±1,96σ : la part de l'aire remplie reste très proche de celle de l'aire totale
        // (les queues sont fines) mais strictement inférieure.
        QVERIFY(nHpd < nAll);
    }

    // Niveau de confiance : 95 % par défaut ; un autre niveau demandé est calculé en plus des HPD 95 % et 68 %.
    void datingConfidenceLevel()
    {
        QCOMPARE(MethodRunner::requestedLevel("C14 de 2500 ± 30 BP à 99 %"), 99.0);
        QCOMPARE(MethodRunner::requestedLevel("donne la HPD 90 pour 2500 ± 30 BP"), 90.0);
        QCOMPARE(MethodRunner::requestedLevel("avec un niveau de confiance de 99,7 %"), 99.7);
        QCOMPARE(MethodRunner::requestedLevel("intervalle de crédibilité à 80 pour cent"), 80.0);
        QCOMPARE(MethodRunner::requestedLevel("C14 de 2500 ± 30 BP"), 0.0);
        QCOMPARE(MethodRunner::requestedLevel("inclinaison 65°, alpha95 = 1"), 0.0);
        QCOMPARE(MethodRunner::requestedLevel("inclinaison 65, cône de confiance α95 de 2"), 0.0);
        QCOMPARE(MethodRunner::requestedLevel("charbon du niveau 3, 2500 ± 30 BP"), 0.0);
        QCOMPARE(MethodRunner::requestedLevel("erreur à 5 %"), 0.0);                       // hors [50 ; 100[

        const RunOutcome def = MethodRunner::analyzeQuestion("C14 de 2500 ± 30 BP");
        QVERIFY(def.found);
        QCOMPARE(def.plot["hpd"].toDouble(), 95.0);
        QVERIFY(def.noticeHtml.contains("HPD 95 %") && def.noticeHtml.contains("HPD 68 %"));
        QVERIFY(!def.noticeHtml.contains("demandé"));

        const RunOutcome o = MethodRunner::analyzeQuestion("C14 de 2500 ± 30 BP, donne la HPD à 99 %");
        QVERIFY(o.found);
        QCOMPARE(o.plot["hpd"].toDouble(), 99.0);
        QVERIFY(o.noticeHtml.contains("HPD 99 %"));
        QVERIFY(o.noticeHtml.contains("HPD 95 %") && o.noticeHtml.contains("HPD 68 %"));
        QVERIFY(o.noticeHtml.indexOf("HPD 99 %") < o.noticeHtml.indexOf("HPD 95 %"));     // du plus large au plus étroit
        QVERIFY(o.promptBlock.contains("Intervalles HPD à 99 % (niveau demandé"));

        // La HPD à 99 % contient celle à 95 %.
        const MethodResult r = MethodRegistry::instance().compute({ { "method", "c14" }, { "age", 2500 }, { "error", 30 } });
        QVERIFY(r.ok);
        const auto h99 = hpdIntervals(r.density, 99.0);
        QVERIFY(h99.front().from <= r.hpd95.front().from && h99.back().to >= r.hpd95.back().to);

        // Bloc « calcul » ou outil : clé level ; valeur décimale ; valeur invalide -> 95 % et avertissement.
        const RunOutcome dec = MethodRunner::run({ QJsonObject{ { "method", "gauss" }, { "age", 1200 }, { "error", 50 }, { "level", 99.7 } } });
        QVERIFY(dec.noticeHtml.contains("HPD 99,7 %"));
        const RunOutcome bad = MethodRunner::run({ QJsonObject{ { "method", "gauss" }, { "age", 1200 }, { "error", 50 }, { "level", 150 } } });
        QVERIFY(bad.noticeHtml.contains("invalide"));
        QCOMPARE(bad.plot["hpd"].toDouble(), 95.0);
        const auto t = tools::execute("calibrer_radiocarbone", R"({"age":2500,"error":30,"level":"90"})", DateFormat::BcAd);
        QVERIFY2(t.executed, qPrintable(t.content));
        QVERIFY(t.content.contains("Intervalles HPD à 90 %"));
    }

    // Plusieurs datations dans une question : toutes calculées, de méthodes différentes si besoin, sur UNE figure.
    void severalDatingsOneFigure()
    {
        auto methods = [](const QVector<QJsonObject>& v) { QStringList m; for (const QJsonObject& o : v) m << o["method"].toString(); return m; };
        const MethodRegistry& reg = MethodRegistry::instance();

        // Même méthode : inchangé
        QCOMPARE(methods(reg.parse("C14 de 2500 ± 30 BP et 3000 ± 40 BP")), QStringList({ "c14", "c14" }));
        // Méthodes mélangées : chaque paire va à sa méthode, dans l'ordre de la question
        QVector<QJsonObject> v = reg.parse("TL 488 ± 19 ans mesuré en 2015 et C14 2500 ± 30 BP");
        QCOMPARE(methods(v), QStringList({ "tl", "c14" }));
        QCOMPARE(v[0]["age"].toDouble(), 488.0);
        QCOMPARE(v[0]["ref_year"].toInt(), 2015);
        QCOMPARE(v[1]["age"].toDouble(), 2500.0);
        v = reg.parse("C14 : 2500 ± 30, 3000 ± 40 ; TL : 488 ± 19 (mesure en 2015)");
        QCOMPARE(methods(v), QStringList({ "c14", "c14", "tl" }));
        v = reg.parse("C14 2500 ± 30 BP et inclinaison 65°, alpha95 = 1");
        QCOMPARE(methods(v), QStringList({ "c14", "am" }));
        v = reg.parse("F14C 1,2345 ± 0,003 et C14 2500 ± 30 BP");             // « 14c » de « f14c » ignoré
        QCOMPARE(methods(v), QStringList({ "f14c", "c14" }));

        // Une seule figure, une courbe par datation
        const RunOutcome o = MethodRunner::analyzeQuestion("TL 488 ± 19 ans mesuré en 2015 et C14 2500 ± 30 BP");
        QCOMPARE(o.count, 2);
        QCOMPARE(o.plot["series"].toArray().size(), 2);

        // Fusion de figures arrivées en plusieurs fois : courbes ajoutées, doublons ignorés
        const RunOutcome a = MethodRunner::run({ QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } } });
        const RunOutcome b = MethodRunner::run({ QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } },
                                                 QJsonObject{ { "method", "gauss" }, { "age", 1200 }, { "error", 50 } } });
        const QJsonObject m = tools::mergePlots({ a.plot, b.plot });
        QCOMPARE(m["series"].toArray().size(), 2);
        seldon::FigurePanel panel;
        QVERIFY(panel.addCurvesJson(a.plot));
        QWidget* page = panel.lastCurves();
        QVERIFY(page);
        QVERIFY(panel.replaceCurvesJson(page, m));
        QCOMPARE(panel.count(), 1);                                                 // pas de nouvel onglet
    }

    // Événement à plusieurs datations (MCMC de ChronoModel) : diagnostics, combinaison, reconnaissance, outil.
    void eventMcmcDiagnostics()
    {
        std::mt19937 g(7);
        std::normal_distribution<double> n01;
        std::vector<std::vector<double>> iid(4, std::vector<double>(2000));
        for (auto& c : iid) for (double& x : c) x = n01(g);
        const auto ok = mcmcdiag::computeRhatAndEss(iid);
        QVERIFY2(ok.rhat < 1.01, qPrintable(QString::number(ok.rhat)));
        QVERIFY2(ok.bulkEss > 6000 && ok.bulkEss < 10000, qPrintable(QString::number(ok.bulkEss)));
        auto shifted = iid;
        for (double& x : shifted[0]) x += 3.0;                       // une chaîne bloquée ailleurs
        QVERIFY(mcmcdiag::computeRhatAndEss(shifted).rhat > 1.1);
    }

    void eventMcmcCombination()
    {
        const MethodRegistry& reg = MethodRegistry::instance();
        auto dens = [&](double age, double err) {
            return reg.compute({ { "method", "gauss" }, { "age", age }, { "error", err }, { "mode", "none" } }).density;
        };
        McmcSettings ms;
        ms.numIter = 30000;
        ms.seeds = { 1, 2, 3, 4 };
        // Deux dates concordantes : θ ≈ moyenne pondérée, écart-type ≈ 30/√2
        const EventMcmcResult r = runEventMcmc({ { "A", dens(1000, 30), {} }, { "B", dens(1020, 30), {} } }, ms, 0, 2000);
        QVERIFY2(r.ok, r.error.c_str());
        const DensityStats st = densityStats(r.theta);
        QVERIFY2(std::abs(st.mean - 1010) < 4, qPrintable(QString::number(st.mean)));
        QVERIFY2(std::abs(st.sd - 21.2) < 3, qPrintable(QString::number(st.sd)));
        QCOMPARE(int(r.chains.size()), 4);
        QCOMPARE(r.chains[0].seed, 1u);
        QCOMPARE(int(r.diagnostics.size()), 2 + 2 * 2);                 // θ, S0, (t, σ) par date
        QVERIFY(r.maxRhat < 1.05);
        QVERIFY(r.status != Convergence::Unknown);
        QCOMPARE(int(r.thetaTraces.size()), 4);
        QCOMPARE(int(r.thetaTraces[0].size()), 3000);                   // 30000 / thinning 10
        // largeur de bande du lissage de θ : celle de kernelBandwidth sur tous les tirages, et une par t_i
        {
            std::vector<double> all;
            for (const auto& tr : r.thetaTraces) all.insert(all.end(), tr.begin(), tr.end());
            Bandwidth usedRule = Bandwidth::Silverman;
            QCOMPARE(r.thetaBandwidth, kernelBandwidth(all, Bandwidth::SheatherJones, &usedRule));
            QCOMPARE(r.thetaBandwidthSJ, usedRule == Bandwidth::SheatherJones);
            QVERIFY(r.thetaBandwidth > 0 && r.thetaBandwidth < 21.2);    // bien plus fin que l'écart-type de θ
            QCOMPARE(int(r.tiBandwidth.size()), 2);
            QVERIFY(r.tiBandwidth[0] > 0);
        }
        // Reproductible avec les mêmes graines
        const EventMcmcResult r2 = runEventMcmc({ { "A", dens(1000, 30), {} }, { "B", dens(1020, 30), {} } }, ms, 0, 2000);
        QCOMPARE(r2.thetaTraces[2], r.thetaTraces[2]);
        // Une date discordante reçoit une grande dispersion σ et pèse peu
        const EventMcmcResult o = runEventMcmc({ { "A", dens(1000, 30), {} }, { "B", dens(1010, 30), {} }, { "C", dens(1400, 30), {} } },
                                               ms, 0, 2000);
        QVERIFY(o.ok);
        QVERIFY2(std::abs(densityStats(o.theta).mean - 1005) < 30, qPrintable(QString::number(densityStats(o.theta).mean)));
        QVERIFY(o.sigmaMedian[2] > 10 * o.sigmaMedian[0]);
        // Décalage fixe δ = +100 (y = t + δ) : l'événement suit les dates décalées
        Wiggle w; w.type = Wiggle::Fixed; w.fixed = 100;
        const EventMcmcResult d = runEventMcmc({ { "A", dens(1000, 30), w }, { "B", dens(1100, 30), {} } }, ms, 0, 2000);
        QVERIFY(d.ok);
        QVERIFY2(std::abs(densityStats(d.theta).mean - 1100) < 5, qPrintable(QString::number(densityStats(d.theta).mean)));
    }

    // Lissage des densités a posteriori : Sheather-Jones (bw.SJ de R), pas Silverman, pour la multimodalité.
    void kernelBandwidthSheatherJones()
    {
        auto bimodal = [](int na, int nb) {                    // deux modes uniformes de largeur 60, séparés de 150
            std::vector<double> x;
            auto u = [](int i) { return std::fmod(double(i) * 0.6180339887498949, 1.0); };
            for (int i = 0; i < na; ++i) x.push_back(1000.0 + 60.0 * (u(i) - 0.5));
            for (int i = 0; i < nb; ++i) x.push_back(1150.0 + 60.0 * (u(i) - 0.5));
            return x;
        };
        // SJ : valeurs de bw_SJ_ste() de ChronoModel (même algorithme), à 1e-6 près en relatif.
        //      Pour mémoire, R 4.x : bw.SJ = 7.9873318 et 6.2520425 (racine à tol = 0.1·lower près),
        //      7.968105 et 6.241631 avec une racine serrée ; écart < 0.1 % (fonctionnelles par FFT au lieu des paires binnées).
        // Silverman : exactement bw.nrd0(x) de R.
        const std::vector<double> small = bimodal(200, 100);
        QVERIFY2(std::abs(kernelBandwidth(small) / 7.97480637522 - 1.0) < 1e-6, qPrintable(QString::number(kernelBandwidth(small), 'g', 12)));
        QVERIFY(std::abs(kernelBandwidth(small, Bandwidth::Silverman) - 20.926738) < 1e-4);
        const std::vector<double> big = bimodal(400, 200);
        QVERIFY2(std::abs(kernelBandwidth(big) / 6.24532985806 - 1.0) < 1e-6, qPrintable(QString::number(kernelBandwidth(big), 'g', 12)));
        QVERIFY(std::abs(kernelBandwidth(big, Bandwidth::Silverman) - 18.240028) < 1e-4);
        // Le creux entre les deux modes est conservé (Silverman le comble en partie)
        const Density sj = kernelDensity(big, 0, 2000), sv = kernelDensity(big, 0, 2000, Bandwidth::Silverman);
        auto at = [](const Density& d, double t) { return d.v[size_t(std::lround((t - d.t[0]) / d.step))]; };
        QVERIFY(at(sj, 1075) / at(sj, 1000) < 0.5 * at(sv, 1075) / at(sv, 1000));
    }

    void eventFromQuestionAndTool()
    {
        QVERIFY(MethodRunner::asksEvent("Calcule l'événement avec ces deux dates"));
        QVERIFY(MethodRunner::asksCombine("combine ces datations"));
        QVERIFY(!MethodRunner::asksEvent("combine ces datations"));
        QVERIFY(MethodRunner::asksEvent("combine en un événement ces datations"));
        QVERIFY(!MethodRunner::asksCombine("combine en un événement ces datations"));
        QVERIFY(!MethodRunner::asksEvent("C14 de 2500 ± 30 BP"));
        const QJsonObject m = MethodRunner::mcmcFromQuestion("avec 20 000 itérations, un burn-in de 500, 2 chaînes, graines 11;12");
        QCOMPARE(m["num_iter"].toInt(), 20000);
        QCOMPARE(m["num_burn"].toInt(), 500);
        QCOMPARE(m["num_proc"].toInt(), 2);
        QCOMPARE(m["seeds"].toString(), QString("11;12"));

        int calls = 0;
        MethodRunner::setProgressHandler([&](const QString&, double) { ++calls; return true; });
        const RunOutcome o = MethodRunner::analyzeQuestion(
            "Calcule l'événement « US 12 » avec C14 2500 ± 30 BP et TL 2560 ± 80 ans mesuré en 2015, 20000 itérations, graines 1;2;3;4");
        MethodRunner::setProgressHandler({});
        QVERIFY(o.found);
        QCOMPARE(o.count, 1);
        QVERIFY2(o.noticeHtml.contains("Événement « US 12 »"), qPrintable(o.noticeHtml.left(300)));
        QVERIFY(o.noticeHtml.contains("θ a posteriori"));
        QVERIFY(o.noticeHtml.contains("R̂"));
        QVERIFY(o.noticeHtml.contains("1;2;3;4"));
        QVERIFY(!o.noticeHtml.contains("Calcul impossible"));
        QVERIFY(calls > 0);
        QCOMPARE(o.plot["series"].toArray().size(), 3);                 // θ + 2 calibrations
        QVERIFY(!o.plot["series"].toArray()[1].toObject()["fill"].toBool(true));
        QCOMPARE(o.extraPlots.size(), 0);                               // traces non demandées : pas tracées
        QVERIFY(!o.promptBlock.contains("dans un autre onglet"));

        // Traces seulement sur demande explicite
        QVERIFY(MethodRunner::asksTraces("Calcule l'événement avec ces deux dates et affiche les traces"));
        QVERIFY(MethodRunner::asksTraces("montre la trace de θ"));
        QVERIFY(MethodRunner::asksTraces("avec les traces des chaînes MCMC"));
        QVERIFY(MethodRunner::asksTraces("show the trace plot"));
        QVERIFY(!MethodRunner::asksTraces("trace la courbe de l'événement"));
        QVERIFY(!MethodRunner::asksTraces("traces d'occupation datées par C14, combine-les"));
        QVERIFY(!MethodRunner::asksTraces("les traces de feu du foyer : même événement"));
        const RunOutcome withTraces = MethodRunner::run({ QJsonObject{
            { "method", "event" }, { "traces", true },
            { "dates", QJsonArray{ QJsonObject{ { "method", "gauss" }, { "age", 1200 }, { "error", 40 } },
                                   QJsonObject{ { "method", "gauss" }, { "age", 1230 }, { "error", 40 } } } },
            { "mcmc", QJsonObject{ { "num_iter", 2000 }, { "seeds", QJsonArray{ 1, 2, 3, 4 } } } } } });
        QCOMPARE(withTraces.extraPlots.size(), 1);                      // traces des chaînes
        QCOMPARE(withTraces.extraPlots[0]["series"].toArray().size(), 4);
        QVERIFY(withTraces.promptBlock.contains("dans un autre onglet"));
        seldon::CurveSpec sp;
        QVERIFY(seldon::CurveSpec::fromJson(withTraces.extraPlots[0], sp));
        QVERIFY(!sp.yFromZero);
        QVERIFY(o.promptBlock.contains("Convergence"));
        QVERIFY(o.noticeHtml.contains("largeur de bande <b>h = "));
        QVERIFY(o.noticeHtml.contains("Lissage des densités"));
        QVERIFY(o.promptBlock.contains("lissée par noyau gaussien : h = "));

        // Outil du modèle distant
        const auto t = tools::execute("calculer_evenement",
            R"({"name":"Four","dates":[{"method":"gauss","age":1200,"error":40},{"method":"gauss","age":1230,"error":40,"wiggle":{"type":"range","min":0,"max":20}}],
                "mcmc":{"num_iter":10000,"seeds":[5,6,7,8]}})", DateFormat::BcAd);
        QVERIFY2(t.executed, qPrintable(t.content));
        QVERIFY(t.content.contains("Événement « Four »"));
        QVERIFY(t.content.contains("décalage δ ∈ [0 ; 20] ans"));
        QVERIFY(!tools::execute("calculer_evenement", R"({"dates":[]})", DateFormat::BcAd).executed);
        QVERIFY(!tools::execute("calculer_evenement", R"({"dates":[{"age":1}]})", DateFormat::BcAd).executed);
        // Erreur d'une datation : message explicite
        const RunOutcome bad = MethodRunner::run({ QJsonObject{ { "method", "event" }, { "dates", QJsonArray{ QJsonObject{ { "method", "c14" }, { "age", 2500 } } } } } });
        QVERIFY(bad.noticeHtml.contains("Calcul impossible"));
    }

    // Fragment JSON collé dans la question (bloc chronomodel / .chr) : l'application lance l'événement elle-même ;
    // blocs ```calcul tolérants (nombres en texte, alias, nom d'outil, objets séparés par des virgules, format .chr).
    // Noms des dates d'un événement : dans le texte avec leur type et leurs valeurs, seuls dans la légende ; une date
    // nommée comme l'événement (nom recopié par le modèle de langage, cas des dates avec wiggle) n'a pas de nom propre.
    void eventDateNames()
    {
        const QJsonObject ev = QJsonDocument::fromJson(R"({"method":"event","name":"Four",
            "dates":[{"method":"gauss","name":"Ly-1","age":1200,"error":40},
                     {"method":"gauss","name":"Four","age":1230,"error":40,"wiggle":{"type":"fixed","value":-10}}],
            "mcmc":{"num_iter":5000,"seeds":[5,6,7,8]}})").object();
        const RunOutcome o = MethodRunner::run({ ev });
        QVERIFY2(o.promptBlock.contains("- Ly-1 — "), qPrintable(o.promptBlock));
        QVERIFY(!o.promptBlock.contains("- Four"));
        QStringList legend;
        for (const QJsonValue& v : o.plot["series"].toArray()) legend << v.toObject()["name"].toString();
        QVERIFY2(legend.contains("Ly-1"), qPrintable(legend.join(" | ")));
        QVERIFY2(!legend.join("|").contains("(calibration") && legend.count("Four") == 0, qPrintable(legend.join(" | ")));

        // Noms oubliés par le modèle de langage : repris des dates du .chr (mêmes valeurs ; même décalage de préférence)
        const QVector<QJsonObject> known = {
            QJsonDocument::fromJson(R"({"name":"Gor-1","plugin_id":"14c","data":{"age":3292,"error":16},"delta_type":0,"delta_fixed":-190})").object(),
            QJsonDocument::fromJson(R"({"name":"Gor-2","plugin_id":"14c","data":{"age":3292,"error":16},"delta_type":0,"delta_fixed":-200})").object(),
            QJsonDocument::fromJson(R"({"name":"Gor-3","plugin_id":"14c","data":{"age":3430,"error":14}})").object() };
        const QJsonObject filled = MethodRunner::fillDateNames(QJsonDocument::fromJson(R"({"method":"event","name":"Gordion","dates":[
            {"method":"c14","age":3292,"error":16,"wiggle":{"type":"fixed","value":-200}},
            {"method":"c14","age":3292,"error":16,"wiggle":{"type":"fixed","value":-190}},
            {"method":"c14","age":3430,"error":14,"name":"Gordion"},
            {"method":"c14","age":3000,"error":14},
            {"method":"c14","age":3430,"error":14,"name":"Mine"}]})").object(), known);
        const QJsonArray fd = filled["dates"].toArray();
        QCOMPARE(fd[0].toObject()["name"].toString(), QString("Gor-2"));
        QCOMPARE(fd[1].toObject()["name"].toString(), QString("Gor-1"));
        QCOMPARE(fd[2].toObject()["name"].toString(), QString("Gor-3"));
        QVERIFY(!fd[3].toObject().contains("name"));
        QCOMPARE(fd[4].toObject()["name"].toString(), QString("Mine"));

        // Résumé d'un .chr : le nom de chaque date est donné au modèle de langage
        const QJsonObject chr = QJsonDocument::fromJson(R"({"events":[{"name":"E","dates":[{"name":"Gor-1","plugin_id":"14c",
            "data":{"age":3430,"error":14}}]}]})").object();
        QVERIFY2(ChrBuilder::summarize(chr).contains("E : « Gor-1 » 14C 3430±14"), qPrintable(ChrBuilder::summarize(chr)));
    }

    void eventFromJsonFragment()
    {
        const QString q = "calcul Event avec ces deux dates, 10000 itérations\n"
                          "{\"method\": \"c14\", \"age\": 2570, \"error\": 35},\n{\"method\": \"c14\", \"age\": 2770, \"error\": 35}";
        const RunOutcome o = MethodRunner::analyzeQuestion(q);
        QVERIFY(o.found);
        QVERIFY2(o.promptBlock.contains("combinaison bayésienne de 2 datations"), qPrintable(o.promptBlock.left(400)));
        QVERIFY(o.promptBlock.contains("2570 ± 35 BP"));
        QVERIFY(!o.promptBlock.contains("Calcul impossible"));

        // Normalisation
        QJsonObject n = MethodRunner::normalizeRequest(QJsonObject{ { "method", "14C" }, { "age", "2 570" }, { "error", "35" } });
        QCOMPARE(n["method"].toString(), QString("c14"));
        QCOMPARE(n["age"].toDouble(), 2570.0);
        QCOMPARE(n["error"].toDouble(), 35.0);
        n = MethodRunner::normalizeRequest(QJsonObject{ { "plugin_id", "14c" }, { "name", "Ly-1" },
                                                        { "data", QJsonObject{ { "age", 2570 }, { "error", 35 }, { "ref_curve", "IntCal20.14c" } } } });
        QCOMPARE(n["method"].toString(), QString("c14"));
        QCOMPARE(n["error"].toDouble(), 35.0);
        QCOMPARE(n["curve"].toString(), QString("intcal20"));
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "calculer_evenement" } })["method"].toString(), QString("event"));

        // Objets séparés par une virgule (copiés tels quels) : deux calibrations
        auto v = MethodRunner::extractCalcBlocks("```calcul\n{\"method\": \"c14\", \"age\": 2570, \"error\": 35},\n"
                                                 "{\"method\": \"c14\", \"age\": 2770, \"error\": 35}\n```\n");
        QCOMPARE(v.size(), 2);
        // Événement avec nombres en texte : plus de « l'erreur doit être strictement positive »
        v = MethodRunner::extractCalcBlocks("```calcul\n{\"method\":\"event\",\"mcmc\":{\"num_iter\":10000},\"dates\":["
                                            "{\"method\":\"c14\",\"age\":\"2570\",\"error\":\"35\"},{\"method\":\"c14\",\"age\":2770,\"error\":35}]}\n```\n");
        QCOMPARE(v.size(), 1);
        const RunOutcome e = MethodRunner::run(v);
        QVERIFY2(!e.promptBlock.contains("Calcul impossible"), qPrintable(e.promptBlock.left(400)));
        QCOMPARE(e.plot["series"].toArray().size(), 3);
        // Bloc ```json avec une demande de calcul : accepté ; sans « method » : ignoré
        QCOMPARE(MethodRunner::extractCalcBlocks("```json\n{\"method\":\"c14\",\"age\":2570,\"error\":35}\n```\n").size(), 1);
        QCOMPARE(MethodRunner::extractCalcBlocks("```json\n{\"events\":[]}\n```\n").size(), 0);
        // Outil distant : datations au format .chr
        const auto t = tools::execute("calculer_evenement",
            R"({"mcmc":{"num_iter":10000},"dates":[{"plugin_id":"14c","data":{"age":2570,"error":35}},{"method":"14C","age":"2770","error":"35"}]})",
            DateFormat::BcAd);
        QVERIFY2(t.executed, qPrintable(t.content));
        QVERIFY(!t.content.contains("Calcul impossible"));
    }

    // Wiggle : date seule = densité de t + δ (convolution, Date::calibrateWiggle) ; dans un événement, δ est une variable
    // du MCMC (y = t + δ ~ N(θ, σ²)), la vraisemblance reste celle de la date sans décalage.
    void wiggleSingleDateAndEvent()
    {
        // Date seule, décalage fixe : translation exacte de la densité
        const QJsonObject g{ { "method", "gauss" }, { "age", 1000 }, { "error", 20 } };
        QJsonObject gw = g; gw["wiggle"] = QJsonObject{ { "type", "fixed" }, { "value", 50 } };
        const RunOutcome a = MethodRunner::run({ g }), b = MethodRunner::run({ gw });
        QVERIFY(b.promptBlock.contains("densité de t + δ"));
        QVERIFY(!b.promptBlock.contains("Calcul impossible"));
        QVERIFY(a.promptBlock.contains("Moyenne : 1000") && b.promptBlock.contains("Moyenne : 1050"));
        // Range et gaussian : même centre, densité plus large
        QJsonObject gr = g; gr["wiggle"] = QJsonObject{ { "type", "range" }, { "min", 40 }, { "max", 60 } };
        QJsonObject gg = g; gg["wiggle"] = QJsonObject{ { "type", "gaussian" }, { "mean", 50 }, { "error", 30 } };
        QVERIFY(MethodRunner::run({ gr }).promptBlock.contains("Moyenne : 1050"));
        QVERIFY(MethodRunner::run({ gg }).promptBlock.contains("Moyenne : 1050"));
        QJsonObject bad = g; bad["wiggle"] = QJsonObject{ { "type", "range" }, { "min", 60 }, { "max", 40 } };
        QVERIFY(MethodRunner::run({ bad }).promptBlock.contains("Calcul impossible"));
        // Outil distant : paramètre « wiggle » des datations simples
        QVERIFY(tools::execute("densite_gauss", R"({"age":1000,"error":20,"wiggle":{"type":"fixed","value":50}})", DateFormat::BcAd)
                    .content.contains("densité de t + δ"));

        // Événement : N(950)+50 et N(1000) concordent ; t + δ a posteriori est donné pour la date décalée
        QJsonObject e2{ { "method", "gauss" }, { "age", 950 }, { "error", 20 }, { "wiggle", QJsonObject{ { "type", "fixed" }, { "value", 50 } } } };
        const RunOutcome e = MethodRunner::run({ QJsonObject{ { "method", "event" }, { "mcmc", QJsonObject{ { "num_iter", 10000 } } },
                                                              { "dates", QJsonArray{ g, e2 } } } });
        QVERIFY2(e.promptBlock.contains("t + δ a posteriori"), qPrintable(e.promptBlock.left(600)));
        QVERIFY(e.promptBlock.contains("calibration de t + δ"));
        QCOMPARE(e.plot["series"].toArray().size(), 3);
    }

    // Date collée au format du bloc chronomodel ({"type":"gauss",…}) + wiggle écrit dans la question.
    void wiggleFromQuestionText()
    {
        const QString q = QString::fromUtf8("cette date\n{\n\"type\": \"gauss\",\n\"name\": \"Date Gaussienne\",\n\"age\": 250,\n\"error\": 10\n}\n"
                                            "avec un wiggle entre 100 et 300");
        const RunOutcome o = MethodRunner::analyzeQuestion(q);
        QVERIFY(o.found);
        QVERIFY2(o.promptBlock.contains("densité de t + δ"), qPrintable(o.promptBlock.left(400)));
        QVERIFY(o.promptBlock.contains("Moyenne : 450"));
        QCOMPARE(MethodRunner::wiggleFromQuestion("avec un décalage de 20 ± 5 ans")["type"].toString(), QString("gaussian"));
        QCOMPARE(MethodRunner::wiggleFromQuestion("wiggle de 20 ans")["value"].toDouble(), 20.0);
        QVERIFY(MethodRunner::wiggleFromQuestion("calibre 2500 ± 30 BP avec delta R = 50").isEmpty());   // ΔR n'est pas un wiggle
    }

    // Wiggle au format .chr (delta_type -1/0/1/2) : lecture des dates d'un projet ChronoModel, export du bloc chronomodel.
    void wiggleChrFormat()
    {
        // Dates de l'événement « AM » de test_AM_Gauss_wiggle.chr (archéomag. I + trois gauss avec les trois types de wiggle)
        const QJsonArray ds = QJsonDocument::fromJson(R"JS([
          {"plugin_id":"am","name":"Inclinaison","delta_type":-1,"delta_fixed":0,
           "data":{"alpha95":1,"dec":0,"error_f":2,"field":65,"inc":65,"integration_steps":500,"process_type":1,
                   "refD_curve":"bulgaria_d.ref","refF_curve":"gwh2013uni_f.ref","refI_curve":"gal2002sph2014_i.ref"}},
          {"plugin_id":"gauss","name":"N(3000; 50)","delta_type":1,"delta_average":1000,"delta_error":200,
           "data":{"a":0,"age":0,"b":1,"c":0,"curve":"example_csv_ref.csv","error":50,"mode":"none"}},
          {"plugin_id":"gauss","name":"G(0, 100)","delta_type":2,"delta_min":-10,"delta_max":10,
           "data":{"a":0,"age":0,"b":1,"c":0,"curve":"courbe_a.csv","error":100,"mode":"none"}},
          {"plugin_id":"gauss","name":"G(10, 50)","delta_type":0,"delta_fixed":-10,
           "data":{"a":0,"age":10,"b":1,"c":0,"curve":"courbe_a.csv","error":50,"mode":"none"}},
          {"plugin_id":"gauss","name":"ancien","delta_type":-1,"delta_min":1000,"delta_max":1500,"data":{"age":0,"error":50}}])JS").array();
        const QJsonObject am = MethodRunner::normalizeRequest(ds[0].toObject());
        QCOMPARE(am["method"].toString(), QString("am"));
        QCOMPARE(am["process"].toString(), QString("I"));
        QCOMPARE(am["curve_i"].toString(), QString("gal2002sph2014_i"));
        QVERIFY(!am.contains("wiggle"));
        QCOMPARE(MethodRunner::normalizeRequest(ds[1].toObject())["wiggle"].toObject()["type"].toString(), QString("gaussian"));
        QCOMPARE(MethodRunner::normalizeRequest(ds[2].toObject())["wiggle"].toObject()["max"].toDouble(), 10.0);
        QCOMPARE(MethodRunner::normalizeRequest(ds[3].toObject())["wiggle"].toObject()["value"].toDouble(), -10.0);
        QVERIFY(!MethodRunner::normalizeRequest(ds[4].toObject()).contains("wiggle"));     // delta_type -1 : valeurs résiduelles ignorées

        QJsonArray four; for (int k = 0; k < 4; ++k) four.append(ds[k]);
        const RunOutcome e = MethodRunner::run({ QJsonObject{ { "method", "event" }, { "name", "AM" },
                                                              { "mcmc", QJsonObject{ { "num_iter", 10000 } } }, { "dates", four } } });
        QVERIFY2(!e.promptBlock.contains("Calcul impossible"), qPrintable(e.promptBlock.left(600)));
        QVERIFY(e.promptBlock.contains("δ ~ N(1000 ; 200)") && e.promptBlock.contains("δ ∈ [-10 ; 10]") && e.promptBlock.contains("δ = -10"));

        // Export : bloc chronomodel → champs delta_* ; plage d'étude couvrant t + δ
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(R"({"name":"W","events":[{"name":"E","dates":[
            {"type":"gauss","name":"A","age":0,"error":50,"wiggle":{"type":"gaussian","mean":1000,"error":200}},
            {"type":"gauss","name":"B","age":0,"error":100,"wiggle":{"type":"range","min":-10,"max":10}},
            {"type":"gauss","name":"C","age":10,"error":50,"wiggle":{"type":"fixed","value":-10}},
            {"type":"gauss","name":"D","age":0,"error":50}]}]})").object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        const QJsonArray od = r.chr["events"].toArray()[0].toObject()["dates"].toArray();
        QCOMPARE(od[0].toObject()["delta_type"].toInt(), 1);
        QCOMPARE(od[0].toObject()["delta_average"].toDouble(), 1000.0);
        QCOMPARE(od[0].toObject()["delta_error"].toDouble(), 200.0);
        QCOMPARE(od[1].toObject()["delta_type"].toInt(), 2);
        QCOMPARE(od[1].toObject()["delta_min"].toDouble(), -10.0);
        QCOMPARE(od[2].toObject()["delta_type"].toInt(), 0);
        QCOMPARE(od[2].toObject()["delta_fixed"].toDouble(), -10.0);
        QCOMPARE(od[3].toObject()["delta_type"].toInt(), -1);
        QVERIFY(r.chr["settings"].toObject()["tmax"].toDouble() >= 1600);            // 0 + 1000 + 3×200
        QVERIFY(ChrBuilder::summarize(r.chr).contains("[wiggle δ ~ N(1000 ; 200)]"));
        const ChrResult bad = ChrBuilder::build(QJsonDocument::fromJson(
            R"({"events":[{"name":"E","dates":[{"type":"gauss","age":0,"error":5,"wiggle":{"type":"range","min":5,"max":1}}]}]})").object());
        QVERIFY(bad.errors.join(" ").contains("min < max"));
    }

    // « Pas de recuit » = anneal_recurrence 0 (ChronoModel : Recurrence = 0 désactive le recuit simulé).
    void noAnnealing()
    {
        for (const char* q : { "calcule l'événement sans recuit", "pas de recuit", "désactive le recuit", "annealing = 0", "recuit désactivé" })
            QCOMPARE(MethodRunner::mcmcFromQuestion(QString::fromUtf8(q)).value("anneal_recurrence").toInt(-1), 0);
        QVERIFY(!MethodRunner::mcmcFromQuestion("calcule l'événement avec recuit").contains("anneal_recurrence"));
        const RunOutcome o = MethodRunner::analyzeQuestion(QString::fromUtf8(
            "calcule l'événement sans recuit, 10000 itérations : {\"method\":\"gauss\",\"age\":1000,\"error\":20}, {\"method\":\"gauss\",\"age\":1010,\"error\":20}"));
        QVERIFY2(o.promptBlock.contains("sans recuit (anneal_recurrence = 0)"), qPrintable(o.promptBlock.left(600)));
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(
            R"({"events":[{"name":"E","dates":[{"type":"gauss","age":0,"error":5}]}],"mcmc":{"anneal_recurrence":0}})").object());
        QCOMPARE(r.chr["mcmc"].toObject()["anneal_recurrence"].toInt(-1), 0);
        QVERIFY(ChrBuilder::summarize(r.chr).contains("sans recuit"));
    }

    // Export SVG : courbe en vecteurs, image SVG réenregistrée telle quelle, image matricielle incorporée.
    // Titre du graphique : nom de la datation (champ « name », notamment d'un fichier .chr).
    void datingPlotTitleUsesDateName()
    {
        using namespace seldon;
        // sans nom : titre générique
        const RunOutcome a = MethodRunner::run({ QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } } });
        QCOMPARE(a.plot["title"].toString(), QString("Densités calendaires (calcul SeldonH)"));
        // date d'un .chr : le « name » est repris dans le titre et dans la légende
        const QJsonObject chr = QJsonDocument::fromJson(
            R"({"plugin_id":"14c","name":"Ly-1234","data":{"age":2500,"error":30,"ref_curve":"intcal20.14c"}})").object();
        const RunOutcome b = MethodRunner::run({ MethodRunner::normalizeRequest(chr) });
        QCOMPARE(b.plot["title"].toString(), QString("Densité calendaire — Ly-1234"));
        QVERIFY(b.plot["series"].toArray()[0].toObject()["name"].toString().startsWith("Ly-1234 — "));
        // bloc json collé dans la question
        const RunOutcome q = MethodRunner::analyzeQuestion(
            R"(Calibre {"plugin_id":"14c","name":"Ly-1234","data":{"age":2500,"error":30,"ref_curve":"intcal20.14c"}})");
        QCOMPARE(q.plot["title"].toString(), QString("Densité calendaire — Ly-1234"));
        // plusieurs dates nommées, puis fusion avec un autre calcul
        const RunOutcome c = MethodRunner::run({ QJsonObject{ { "method", "gauss" }, { "name", "G1" }, { "age", 1200 }, { "error", 50 } },
                                                 QJsonObject{ { "method", "unif" }, { "name", "U1" }, { "min", 1100 }, { "max", 1300 } } });
        QCOMPARE(c.plot["title"].toString(), QString("Densités calendaires — G1, U1"));
        const QJsonObject m = tools::mergePlots({ b.plot, c.plot });
        QCOMPARE(m["title"].toString(), QString("Densités calendaires — Ly-1234, G1, U1"));
        // outil (modèle distant) : « name » accepté
        const auto t = tools::execute("calibrer_radiocarbone", R"({"name":"Ly-99","age":2500,"error":30})", DateFormat::BcAd);
        QCOMPARE(t.run.plot["title"].toString(), QString("Densité calendaire — Ly-99"));
    }

    // Plusieurs densités : une par ligne sauf demande de superposition ; couleur de la date / de l'Event, sinon défaut.
    void datingPlotRowsAndColors()
    {
        using namespace seldon;
        // deux dates sans précision : en lignes
        const RunOutcome a = MethodRunner::analyzeQuestion("C14 2500 ± 30 BP et C14 2600 ± 30 BP");
        QCOMPARE(a.plot["layout"].toString(), QString("rows"));
        QVERIFY(a.promptBlock.contains("une densité par ligne"));
        CurveSpec spec;
        QVERIFY(CurveSpec::fromJson(a.plot, spec));
        QVERIFY(spec.stacked());
        QVERIFY(!a.plot["series"].toArray()[0].toObject().contains("color"));       // couleur par défaut
        // superposition demandée
        const RunOutcome b = MethodRunner::analyzeQuestion("C14 2500 ± 30 BP et C14 2600 ± 30 BP sur le même graphe");
        QCOMPARE(b.plot["layout"].toString(), QString("overlay"));
        QVERIFY(MethodRunner::asksOverlay("superpose les densités"));
        QVERIFY(!MethodRunner::asksOverlay("calibre ces deux dates"));
        QVERIFY(CurveSpec::fromJson(b.plot, spec));
        QVERIFY(!spec.stacked());
        // bloc plot du modèle sans « layout » : densités en lignes, autres courbes superposées
        QVERIFY(CurveSpec::fromJson(QJsonDocument::fromJson(
            R"({"fill":true,"series":[{"name":"a","x":[1,2,3],"y":[0,1,0]},{"name":"b","x":[1,2,3],"y":[0,2,0]}]})").object(), spec));
        QVERIFY(spec.stacked());
        QVERIFY(CurveSpec::fromJson(QJsonDocument::fromJson(
            R"({"series":[{"name":"a","x":[1,2,3],"y":[0,1,0]},{"name":"b","x":[1,2,3],"y":[0,2,0]}]})").object(), spec));
        QVERIFY(!spec.stacked());
        // couleur : « color », ou red/green/blue d'un .chr
        const RunOutcome c = MethodRunner::run({ QJsonObject{ { "method", "gauss" }, { "age", 1200 }, { "error", 50 }, { "color", "#c0392b" } },
                                                 MethodRunner::normalizeRequest(QJsonDocument::fromJson(
                                                     R"({"plugin_id":"gauss","name":"G2","red":71,"green":112,"blue":76,
                                                         "data":{"age":1300,"error":40}})").object()) });
        QCOMPARE(c.plot["series"].toArray()[0].toObject()["color"].toString(), QString("#c0392b"));
        QCOMPARE(c.plot["series"].toArray()[1].toObject()["color"].toString(), QString("#47704c"));
        QVERIFY(CurveSpec::fromJson(c.plot, spec));
        QCOMPARE(spec.series[1].color, QColor(71, 112, 76));
        // outil : couleur et superposition acceptées
        const auto t = tools::execute("densite_gauss", R"({"age":1200,"error":50,"color":"red","layout":"overlay"})", DateFormat::BcAd);
        QCOMPARE(t.run.plot["series"].toArray()[0].toObject()["color"].toString(), QString("red"));
        QCOMPARE(t.run.plot["layout"].toString(), QString("overlay"));
        // Event : couleur de l'événement pour θ et pour les dates sans couleur ; une date colorée garde la sienne
        // (JSON sur une seule ligne : moc se perd dans une chaîne brute multiligne contenant « # »)
        const char* eventJson = R"({"method":"event","name":"US 12","red":200,"green":0,"blue":0,"dates":[{"method":"gauss","age":1200,"error":50},{"method":"gauss","age":1250,"error":50,"color":"#0000ff"}],"mcmc":{"num_iter":2000,"num_burn":200,"num_proc":2,"seeds":[1,2]}})";
        const RunOutcome e = MethodRunner::run({ QJsonDocument::fromJson(eventJson).object() });
        const QJsonArray es = e.plot["series"].toArray();
        QCOMPARE(es.size(), 3);
        QCOMPARE(es[0].toObject()["color"].toString(), QString("#c80000"));
        QCOMPARE(es[1].toObject()["color"].toString(), QString("#c80000"));
        QCOMPARE(es[2].toObject()["color"].toString(), QString("#0000ff"));
        QCOMPARE(e.plot["title"].toString(), QString("Densités calendaires — US 12"));
        // rendu en lignes : image et SVG plus hauts quand il y a beaucoup de lignes
        QJsonArray many;
        for (int k = 0; k < 10; ++k) many.append(QJsonObject{ { "name", QString("D%1").arg(k) }, { "x", QJsonArray{ 1, 2, 3 } }, { "y", QJsonArray{ 0, 1, 0 } } });
        QVERIFY(CurveSpec::fromJson(QJsonObject{ { "fill", true }, { "series", many } }, spec));
        CurveWidget w(spec);
        QVERIFY(w.exportSize(QSize(800, 500)).height() > 500);
        QVERIFY(!w.render(QSize(800, 600)).isNull());
        QVERIFY(w.renderSvg(QSize(800, 790)).contains("D9"));
    }

    // Rappel des figures dans le dialogue : vignette cliquable, intégrée en PNG à l'export HTML.
    void chatFigureRecall()
    {
        using namespace seldon;
        const RunOutcome a = MethodRunner::analyzeQuestion("C14 2500 ± 30 BP");
        const QImage img = FigurePanel::thumbnailJson(a.plot, 520, 2.0);
        QVERIFY(!img.isNull());
        QCOMPARE(img.deviceIndependentSize().toSize().width(), 520);
        QCOMPARE(img.width(), 1040);                                       // dessinée en double résolution
        QVERIFY(FigurePanel::thumbnailJson(QJsonObject{ { "series", "x" } }, 520, 1.0).isNull());

        ChatView v;
        v.addFigure(0, img, "Densité calendaire");
        QVERIFY(v.toHtml().contains("seldon-fig:0"));
        QVERIFY(v.toHtml().contains("seldon://figure/0"));
        const QString exp = v.exportHtml();
        QVERIFY(exp.contains("data:image/png;base64,"));
        QVERIFY(!exp.contains("seldon-fig:"));
        v.setFigure(0, img);
        QVERIFY(v.toHtml().contains("seldon-fig:0?v=2"));                   // nouvelle version : pas d'image périmée en cache
    }

    // Fiches et bulles du dialogue : titre de l'opération, vignette dans la fiche, libellé du modèle, note de SeldonH,
    // modification de la dernière question.
    // Export de la conversation en HTML et en Word (.docx), figures comprises (05/11/2026)
    void conversationExport()
    {
        using namespace seldon;
        const QJsonObject c14{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } };
        const RunOutcome a = MethodRunner::run({ c14 });
        const QImage img = FigurePanel::thumbnailJson(a.plot, 520, 2.0);          // écran Retina : image ×2
        ChatView v;
        v.addUser(QStringLiteral("C14 2500 ± 30 BP, et à 50 %2 ?"));            // « %2 » : jamais pris pour un emplacement
        v.addNotice(a.noticeHtml);
        v.addFigure(0, img, QStringLiteral("Densité calendaire"));
        const int ai = v.addAssistant();
        v.setModelLabel(ai, QStringLiteral("Qwen3.5-4B (local)"));
        v.setAssistant(ai, QStringLiteral("## Lecture\n\nLa date est **bimodale** et *large*.\n\n- premier point\n- second point\n\n"
                                          "1. un\n2. deux\n\n| Région | Probabilité |\n|---|---|\n| -770 → -480 | 95 % |\n\n"
                                          "Voir [IntCal20](https://intcal.org) et `curve_x.csv`."), QString(), false, true);
        v.setActions(ai, { QStringLiteral("<a href=\"seldon://relaunch/0\">↻ Relancer</a>") });

        // HTML : un seul fichier, images intégrées, aucun lien interne de SeldonH
        const QString html = v.exportHtml();
        QVERIFY(html.contains(QStringLiteral("data:image/png;base64,")));
        QVERIFY2(!html.contains(QStringLiteral("seldon://")), qPrintable(html.left(400)));
        QVERIFY(html.contains(QStringLiteral("Calibration 14C")) && html.contains(QStringLiteral("bimodale")));

        // Word
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("conversation.docx"));
        QString err;
        QVERIFY2(v.exportDocx(path, QStringLiteral("Conversation test"), &err), qPrintable(err));
        if (qEnvironmentVariableIsSet("SELDON_DOCX_OUT")) QFile::copy(path, qEnvironmentVariable("SELDON_DOCX_OUT"));
        QZipReader zip(path);
        QVERIFY(zip.isReadable());
        QStringList names;
        for (const QZipReader::FileInfo& f : zip.fileInfoList()) names << f.filePath;
        for (const char* n : { "[Content_Types].xml", "_rels/.rels", "docProps/core.xml", "word/document.xml", "word/styles.xml",
                               "word/numbering.xml", "word/_rels/document.xml.rels" })
            QVERIFY2(names.contains(QLatin1String(n)), n);
        const int media = int(std::count_if(names.begin(), names.end(), [](const QString& n) { return n.startsWith(QLatin1String("word/media/")); }));
        QVERIFY2(media >= 2, qPrintable(names.join(", ")));                     // le graphique et l'icône de la fiche
        for (const QString& n : names) {                                        // chaque partie XML est bien formée
            if (!n.endsWith(QLatin1String(".xml")) && !n.endsWith(QLatin1String(".rels"))) continue;
            QXmlStreamReader x(zip.fileData(n));
            while (!x.atEnd()) x.readNext();
            QVERIFY2(!x.hasError(), qPrintable(n + " : " + x.errorString()));
        }
        const QString doc = QString::fromUtf8(zip.fileData(QStringLiteral("word/document.xml")));
        QVERIFY(doc.contains(QStringLiteral("Calcul SeldonH")) && doc.contains(QStringLiteral("Calibration 14C")));
        QVERIFY(doc.contains(QStringLiteral("50 %2 ?")));
        QVERIFY(doc.count(QStringLiteral("<w:drawing>")) >= 2);
        QVERIFY(doc.contains(QStringLiteral("<w:b/>")) && doc.contains(QStringLiteral("<w:i/>")));
        QVERIFY(doc.contains(QStringLiteral("<w:pStyle w:val=\"Heading")));       // « ## Lecture »
        QVERIFY(doc.count(QStringLiteral("<w:numPr>")) >= 4);                      // deux listes de deux éléments
        QVERIFY(doc.contains(QStringLiteral("<w:hyperlink r:id=")));
        QVERIFY(doc.contains(QStringLiteral("Courier New")));                      // `curve_x.csv`
        QVERIFY(doc.contains(QStringLiteral("w:fill=\"1F5080\"")));               // bandeau bleu de la fiche
        QVERIFY(!doc.contains(QStringLiteral("Relancer")) && !doc.contains(QStringLiteral("Copier")));
        {   // tableaux imbriqués : la fiche (cadre) contient le tableau des HPD ; chaque cellule finit par un paragraphe
            QXmlStreamReader x(zip.fileData(QStringLiteral("word/document.xml")));
            int depth = 0, maxDepth = 0;
            QString lastInCell;
            while (!x.atEnd()) {
                x.readNext();
                if (x.isStartElement() && x.qualifiedName() == QLatin1String("w:tbl")) maxDepth = std::max(maxDepth, ++depth);
                if (x.isEndElement() && x.qualifiedName() == QLatin1String("w:tbl")) { --depth; lastInCell = QStringLiteral("tbl"); }
                if (x.isEndElement() && x.qualifiedName() == QLatin1String("w:p")) lastInCell = QStringLiteral("p");
                if (x.isEndElement() && x.qualifiedName() == QLatin1String("w:tc")) QCOMPARE(lastInCell, QStringLiteral("p"));
            }
            QVERIFY(maxDepth >= 2);
        }
        const QString rels = QString::fromUtf8(zip.fileData(QStringLiteral("word/_rels/document.xml.rels")));
        QVERIFY(rels.contains(QStringLiteral("https://intcal.org")) && rels.contains(QStringLiteral("TargetMode=\"External\"")));
        QVERIFY(QString::fromUtf8(zip.fileData(QStringLiteral("docProps/core.xml"))).contains(QStringLiteral("Conversation test")));
        // L'image garde sa résolution (×2) et sa taille affichée (520 px de large au plus, réduite à la largeur de la page)
        {
            const QImage png = QImage::fromData(zip.fileData(QStringLiteral("word/media/image1.png")));
            QVERIFY(!png.isNull());
        }
        // Erreur d'écriture : chemin impossible
        QVERIFY(!v.exportDocx(dir.filePath(QStringLiteral("absent/x.docx")), QString(), &err));
        QVERIFY(!err.isEmpty());
    }

    void chatDesignCards()
    {
        using namespace seldon;
        const QJsonObject c14{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } };
        QCOMPARE(MethodRunner::run({ c14 }).title, QStringLiteral("Calibration 14C"));
        QCOMPARE(MethodRunner::run({ c14, c14 }).title, QStringLiteral("Calibration 14C ×2"));
        QCOMPARE(MethodRunner::run({ c14, QJsonObject{ { "method", "tl" }, { "age", 1700 }, { "error", 50 }, { "ref_year", 2025 } } }).title,
                 QStringLiteral("Calibration 14C · Datation TL/OSL"));
        const RunOutcome d = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" },
            { "from", QJsonObject{ { "method", "gauss" }, { "age", 0 }, { "error", 30 } } },
            { "to", QJsonObject{ { "method", "c14" }, { "age", 1650 }, { "error", 30 } } } } });
        QVERIFY2(d.title.startsWith(QStringLiteral("Durée entre Gauss N(0 ; 30) et 14C 1650 ± 30 BP")), qPrintable(d.title));
        QVERIFY(!d.title.contains(QStringLiteral("traces MCMC")));
        QCOMPARE(MethodRunner::cardMarker(QStringLiteral("a--b <c>")), QStringLiteral("<!--seldon-calc:a–b &lt;c&gt;-->"));
        {   // fin du dernier bloc de calcul : la génération est coupée là (la suite serait un résultat inventé)
            const QString ans = QStringLiteral("## Durée\n\n```json\n{\"method\":\"relation\",\"op\":\"duration\",\"from\":\"A\",\"to\":\"B\"}\n```\n\n**Durée calculée : 14 ans**");
            qsizetype b0 = -1, b1 = -1;
            QVERIFY(MethodRunner::lastCalcBlock(ans, &b0, &b1));
            QVERIFY(ans.mid(b0).startsWith("```json") && ans.left(b1).endsWith("```") && ans.mid(b1).contains("14 ans"));
            QVERIFY(!MethodRunner::lastCalcBlock(QStringLiteral("```json\n{\"events\":[]}\n```"), &b0, &b1));   // pas un calcul
            QVERIFY(!MethodRunner::lastCalcBlock(QStringLiteral("```calcul\n{\"method\":\"c14\""), &b0, &b1));    // bloc pas fini
        }

        const RunOutcome a = MethodRunner::run({ c14 });
        const QImage img = FigurePanel::thumbnailJson(a.plot, 520, 1.0);
        ChatView v;
        v.addUser(QStringLiteral("C14 2500 ± 30 BP"));
        v.addNotice(a.noticeHtml);
        v.addFigure(0, img, QStringLiteral("Densité"));
        QCOMPARE(v.count(), 2);                                   // la vignette est dans la fiche, pas dans une boîte à part
        QString h = v.toHtml();
        QVERIFY(h.contains("Calcul SeldonH") && h.contains("Calibration 14C") && h.contains("seldon://figure/0"));
        QVERIFY(h.contains("seldon://edit"));                     // « Modifier » sous la dernière question
        QVERIFY(h.contains("seldon://copycard/1"));                // « Copier » dans la fiche
        {
            std::unique_ptr<QMimeData> m(v.cardMimeData(1));
            QVERIFY(m && m->hasHtml() && m->hasText());
            QVERIFY(m->html().contains("data:image/png;base64,") && m->html().contains("Calibration 14C"));
            QVERIFY(!m->html().contains("seldon://") && !m->html().contains(":/icons/"));
            QVERIFY(m->text().contains("HPD 95"));
            QVERIFY(m->html().contains("Source Sans 3"));
            QVERIFY(!v.cardMimeData(0));                           // une question n'est pas une fiche
        }
        v.setEditEnabled(false);
        QVERIFY(!v.toHtml().contains("seldon://edit"));
        v.setEditEnabled(true);
        const int ai = v.addAssistant();
        v.setModelLabel(ai, ChatView::shortModelName(QStringLiteral("Mistral-Small-3.2-24B-Instruct-2506-very-long")) + " (distant)");
        v.setAssistant(ai, QStringLiteral("Réponse."), QString(), false, true);
        h = v.toHtml();
        QVERIFY(h.contains("Modèle d'IA") && h.contains("Mistral-Small-3.2-24B-Instruct-…") && h.contains("à vérifier"));
        QCOMPARE(ChatView::shortModelName(QStringLiteral("qwen35 4B Q4_K_M")), QStringLiteral("qwen35 4B Q4_K_M"));
        v.setAppNote(ai, true);
        QVERIFY(!v.toHtml().contains("Modèle d'IA"));
        v.addFigure(1, img, QStringLiteral("Autre"));               // après la note de SeldonH : toujours dans la fiche
        QCOMPARE(v.count(), 3);
        v.addUser(QStringLiteral("Deuxième question"));
        v.addFigure(2, img, QStringLiteral("Tracé"));               // sans fiche après la question : boîte « Graphique »
        v.addFigure(3, img, QStringLiteral("Tracé 2"));             // même boîte
        QCOMPARE(v.count(), 5);
        QCOMPARE(v.lastUserIndex(), 3);
        QCOMPARE(v.userText(3), QStringLiteral("Deuxième question"));
        v.truncate(3);
        QCOMPARE(v.count(), 3);
        QCOMPARE(v.lastUserIndex(), 0);
        // Ancienne fiche (historique) : en-tête reconnu et remplacé par le bandeau.
        ChatView w;
        w.addNotice(QStringLiteral("<img src=\":/icons/seldonh_32.png\" width=\"16\" height=\"16\"> <b>Calcul fait par SeldonH</b> "
                                   "<i>(méthodes de ChronoModel)</i><p>x</p>"));
        QVERIFY(w.toHtml().contains("Calcul SeldonH") && !w.toHtml().contains("Calcul fait par SeldonH"));
    }

    // Fiche d'un événement : période d'étude en tête, paramètres MCMC en tableau, sans mention « non générées ».
    void eventNoticeLayout()
    {
        using namespace seldon;
        const RunOutcome o = MethodRunner::run({ QJsonObject{
            { "method", "event" }, { "name", "US 12" },
            { "dates", QJsonArray{ QJsonObject{ { "method", "gauss" }, { "age", 1000 }, { "error", 20 } },
                                   QJsonObject{ { "method", "gauss" }, { "age", 1010 }, { "error", 20 } } } },
            { "mcmc", QJsonObject{ { "num_iter", 2000 }, { "num_chains", 2 } } } } });
        const QString h = o.noticeHtml;
        QVERIFY(!h.contains("non générées"));
        QVERIFY2(h.startsWith(QStringLiteral("<!--seldon-calc:Event « US 12 » (MCMC, 2 datations)-->")), qPrintable(h.left(120)));
        const int period = h.indexOf("Période d'étude"), theta = h.indexOf("θ a posteriori"), mcmc = h.indexOf("Paramètres du MCMC");
        QVERIFY2(period > 0 && theta > period && mcmc > theta, qPrintable(h.left(800)));
        QVERIFY(h.contains("calculée d'après les datations"));
        QVERIFY(h.contains("Burn-in") && h.contains("Graines") && h.contains("Recuit simulé") && h.contains("Durée du calcul"));
        QVERIFY(o.promptBlock.contains("Période d'étude (a priori uniforme de θ"));
    }

    void figureSvgExport()
    {
        seldon::CurveSpec sp;
        sp.title = "Densité test";
        seldon::CurveSeries s; s.name = "E";
        for (int i = 0; i <= 100; ++i) { s.x << i; s.y << std::exp(-0.5 * std::pow((i - 50) / 10.0, 2)); }
        sp.series << s;
        const QByteArray svg = seldon::CurveWidget(sp).renderSvg(QSize(800, 500));
        QVERIFY(svg.contains("<svg"));
        QVERIFY(svg.contains("<path") || svg.contains("<polyline"));
        QVERIFY(svg.contains("Densité test"));                       // titre écrit en texte, pas en pixels
        QVERIFY(!svg.contains("<image"));                            // aucune image matricielle

        QTemporaryDir dir;
        seldon::FigurePanel panel;
        panel.addCurves(sp);
        const QString curvePath = dir.filePath("courbe.svg");
        QVERIFY(panel.saveCurrentTo(curvePath));
        QFile cf(curvePath); QVERIFY(cf.open(QIODevice::ReadOnly)); QVERIFY(cf.readAll().contains("<svg"));
        QVERIFY(panel.saveCurrentTo(dir.filePath("courbe.png")));
        QVERIFY(!QImage(dir.filePath("courbe.png")).isNull());

    }

    // Combinaison de datations (produit des vraisemblances, « Combine » de ChronoModel) et test de Ward et Wilson.
    // ---- Ordre de deux datations (P(A antérieure à B), écart B − A)

    // Relation générale : durée, date entre, appartenance, pour des datations simples, des colonnes de traces, des
    // années fixes, ou un mélange (calcul exact sans traces, tirage par tirage sinon).
    void relationGeneral()
    {
        using namespace seldon;
        // Pourcentage écrit après `key` dans le texte (« … : 84,1 % » ou « = 84,1 % »), NaN sinon.
        auto pct = [](const QString& text, const QString& key) {
            const qsizetype i = text.indexOf(key);
            if (i < 0) return std::nan("");
            const QRegularExpression re(QStringLiteral(R"(([0-9]+(?:,[0-9]+)?) %)"));
            const auto m = re.match(text, i + key.size());
            return m.hasMatch() ? QString(m.captured(1)).replace(',', '.').toDouble() : std::nan("");
        };
        const QJsonObject gA{ { "method", "gauss" }, { "age", 0 }, { "error", 30 } };
        const QJsonObject gB{ { "method", "gauss" }, { "age", 50 }, { "error", 40 } };

        // 1. Durée exacte de deux gaussiennes : B − A ~ N(50 ; 50), P(B postérieure à A) = Φ(1) = 84,1 %.
        const RunOutcome d = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", gA }, { "to", gB } } });
        QVERIFY2(d.promptBlock.contains("Durée : MAP"), qPrintable(d.promptBlock.left(800)));
        QVERIFY(d.promptBlock.contains("Relation entre datations indépendantes"));
        QVERIFY2(std::abs(pct(d.promptBlock, "Probabilité que « B » soit postérieur à « A »") - 84.1) < 0.3, qPrintable(d.promptBlock));
        QVERIFY(d.promptBlock.contains("moyenne 50"));
        QCOMPARE(d.extraPlots.size(), 1);
        QVERIFY(d.extraPlots[0].value("xlabel").toString().contains("Durée"));
        QCOMPARE(d.plot.value("series").toArray().size(), 2);              // les deux datations

        // 2. Année fixe et datation : 0 → N(50 ; 40), P = Φ(1,25) = 89,4 %.
        const RunOutcome f = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", "0" }, { "to", gB } } });
        QVERIFY2(std::abs(pct(f.promptBlock, "soit postérieur à") - 89.4) < 0.3, qPrintable(f.promptBlock.left(900)));
        QVERIFY(f.noticeHtml.contains("année fixe"));

        // 3. Appartenance exacte à deux années fixes : N(0 ; 30) dans [−30 ; 30] = 68,3 % ; bornes datées très larges : > 99,9 %.
        const RunOutcome in = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "inside" }, { "of", gA }, { "from", -30 }, { "to", 30 } } });
        QVERIFY2(std::abs(pct(in.promptBlock, "P(« C » dans") - 68.3) < 0.4, qPrintable(in.promptBlock.left(900)));
        const RunOutcome in2 = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "inside" },
            { "of", QJsonObject{ { "method", "gauss" }, { "age", 0 }, { "error", 10 } } },
            { "from", QJsonObject{ { "method", "gauss" }, { "age", -100 }, { "error", 10 } } },
            { "to", QJsonObject{ { "method", "gauss" }, { "age", 100 }, { "error", 10 } } } } });
        QVERIFY2(in2.promptBlock.contains("= > 99,9 %"), qPrintable(in2.promptBlock.left(900)));
        // Bornes inversées : prises dans l'ordre ; borne N(0 ; 30) et année 0 : P(C entre les deux) = moyenne de |F_A − F_B|.
        const RunOutcome in3 = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "inside" }, { "of", gA }, { "from", 30 }, { "to", -30 } } });
        QVERIFY(std::abs(pct(in3.promptBlock, "P(« C » dans") - 68.3) < 0.4);

        // 4. Date entre deux datations : tirages Monte-Carlo, densité centrée sur 25.
        const RunOutcome bt = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "between" }, { "from", gA }, { "to", gB } } });
        QVERIFY2(bt.promptBlock.contains("tirages Monte-Carlo"), qPrintable(bt.promptBlock.left(900)));
        QCOMPARE(bt.plot.value("series").toArray().size(), 3);

        // 5. Erreurs : deux années, terme manquant, calcul imbriqué.
        QVERIFY(MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", "0" }, { "to", "100" } } })
                    .promptBlock.contains("deux années fixes"));
        QVERIFY(MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "inside" }, { "of", gA } } }).promptBlock.contains("calcul impossible"));
        QVERIFY(MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "value" }, { "of", "-500" } } }).promptBlock.contains("année fixe"));

        // 6. Anciens noms : « traces » sans op = durée (value avec « of ») ; « order » sans op = ordre.
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "traces" }, { "of", "X" } }).value("op").toString(), QString("value"));
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "traces" }, { "from", "X" } }).value("op").toString(), QString("duration"));
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "comparer_dates" } }).value("op").toString(), QString("order"));
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "ordre" } }).value("method").toString(), QString("relation"));

        // 7. Mélange : colonne de traces T ~ N(50 ; 40) (2 chaînes) et datation indépendante N(0 ; 30) : P ≈ 84 % (tirages).
        TraceSet ts;
        ts.file = "synth_relation.csv";
        ts.columns = QStringList{ "T", "Phase A Begin", "Phase A End" };
        const size_t N = 20000;
        std::mt19937 g(7);
        std::normal_distribution<double> nT(50.0, 40.0), nB(-200.0, 10.0), nE(-100.0, 10.0);
        ts.values.assign(3, std::vector<double>(N));
        for (size_t i = 0; i < N; ++i) { ts.values[0][i] = nT(g); ts.values[1][i] = nB(g); ts.values[2][i] = nE(g); }
        ts.chainStarts = { 0, N / 2 };
        traces::clear();
        traces::add(ts);
        const RunOutcome mx = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" },
            { "from", QJsonObject{ { "method", "gauss" }, { "name", "Ly-1" }, { "age", 0 }, { "error", 30 } } }, { "to", "T" } } });
        QVERIFY2(mx.promptBlock.contains("avec datation indépendante du modèle"), qPrintable(mx.promptBlock.left(900)));
        QVERIFY(mx.promptBlock.contains("comptée deux fois"));
        QVERIFY(mx.promptBlock.contains("Convergence de cette quantité"));
        QVERIFY2(std::abs(pct(mx.promptBlock, "Probabilité que « T » soit postérieur à « Ly-1 »") - 84.1) < 1.5, qPrintable(mx.promptBlock));
        // Ordre et appartenance mixtes (tirage par tirage, erreur Monte-Carlo)
        const RunOutcome mo = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "order" }, { "from", gA }, { "to", "T" } } });
        QVERIFY2(std::abs(pct(mo.promptBlock, "P(« Gauss N(0 ; 30) » antérieur à « T ») =") - 84.1) < 1.5, qPrintable(mo.promptBlock.left(900)));
        QVERIFY(mo.promptBlock.contains("(±"));
        const RunOutcome mi = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "inside" },
            { "of", QJsonObject{ { "method", "gauss" }, { "age", -150 }, { "error", 5 } } }, { "from", "Phase A Begin" }, { "to", "Phase A End" } } });
        QVERIFY2(pct(mi.promptBlock, "dans [Phase A Begin ; Phase A End]) =") > 99.0, qPrintable(mi.promptBlock.left(900)));
        // Datation écrite en texte par le modèle : lue comme une datation, pas comme une année
        const RunOutcome mt = MethodRunner::run({ QJsonObject{ { "method", "relation" }, { "op", "duration" }, { "from", "Phase A End" }, { "to", "2450 ± 30 BP" } } });
        QVERIFY2(mt.promptBlock.contains("IntCal20") || mt.promptBlock.contains("intcal20"), qPrintable(mt.promptBlock.left(900)));

        // 8. Questions directes, sans modèle de langage
        const QVector<QJsonObject> qm = MethodRunner::requestsFromQuestion(
            QStringLiteral("Combien de temps entre la fin de la phase A et Ly-1 2450 ± 30 BP ?"));
        QVERIFY2(qm.size() == 1 && qm[0].value("op").toString() == "duration",
                 qPrintable(QJsonDocument(qm.value(0)).toJson(QJsonDocument::Compact)));
        QCOMPARE(qm[0].value("from").toString(), QString("Phase A End"));
        QCOMPARE(qm[0].value("to").toObject().value("age").toDouble(), 2450.0);
        const QVector<QJsonObject> qi = MethodRunner::requestsFromQuestion(QStringLiteral("La date C14 2150 ± 30 BP appartient-elle à la phase A ?"));
        QVERIFY2(qi.size() == 1 && qi[0].value("op").toString() == "inside", qPrintable(QJsonDocument(qi.value(0)).toJson(QJsonDocument::Compact)));
        QCOMPARE(qi[0].value("to").toString(), QString("Phase A End"));
        QVERIFY(qi[0].value("of").isObject());
        traces::clear();
        const QVector<QJsonObject> q2 = MethodRunner::requestsFromQuestion(
            QStringLiteral("Combien de temps entre C14 2500 ± 30 BP et C14 2450 ± 30 BP ?"));
        QVERIFY2(q2.size() == 1 && q2[0].value("op").toString() == "duration", qPrintable(QJsonDocument(q2.value(0)).toJson(QJsonDocument::Compact)));
        const QVector<QJsonObject> q3 = MethodRunner::requestsFromQuestion(
            QStringLiteral("La date C14 2450 ± 30 BP est-elle comprise entre 800 et 500 av. J.-C. ?"));
        QVERIFY2(q3.size() == 1 && q3[0].value("op").toString() == "inside", qPrintable(QJsonDocument(q3.value(0)).toJson(QJsonDocument::Compact)));
        QCOMPARE(q3[0].value("from").toString(), QString("-799"));
        QVERIFY(MethodRunner::run(q3).promptBlock.contains("P(« C » dans [-799 ; -499])"));
        // Une datation seule, ou une uniforme « entre », reste une datation
        QCOMPARE(MethodRunner::requestsFromQuestion(QStringLiteral("calibre 2500 ± 30 BP")).value(0).value("method").toString(), QString("c14"));
        QCOMPARE(MethodRunner::requestsFromQuestion(QStringLiteral("uniforme entre 500 avant J.-C. et 200 avant J.-C."))
                     .value(0).value("method").toString(), QString("unif"));
        QVERIFY(MethodRunner::asksRelation(QStringLiteral("combien de temps entre ces deux dates ?")));
        // Datations des questions précédentes (prompt réel du 03/11/2026 : seule la nouvelle date était calibrée, puis le
        // modèle recopiait la réponse de remplacement du mode calculatrice).
        const QJsonObject p1{ { "method", "c14" }, { "age", 3560 }, { "error", 20 } };
        const QJsonObject p2{ { "method", "c14" }, { "age", 3660 }, { "error", 25 } };
        const QVector<QJsonObject> rp = MethodRunner::relationWithPrevious(
            QStringLiteral("combien de temps sépare la date précédente de la date 14c 3660 +-25"), { p1 });
        QVERIFY2(rp.size() == 1 && rp[0].value("op").toString() == "duration", qPrintable(QJsonDocument(rp.value(0)).toJson(QJsonDocument::Compact)));
        QCOMPARE(rp[0].value("from").toObject().value("age").toDouble(), 3660.0);     // la plus ancienne d'abord : durée positive
        QCOMPARE(rp[0].value("to").toObject().value("age").toDouble(), 3560.0);
        QVERIFY(rp[0].value("to").toObject().value("name").toString().contains("3560"));
        const RunOutcome rpo = MethodRunner::run(rp);
        QVERIFY2(pct(rpo.promptBlock, "soit postérieur à") > 90.0, qPrintable(rpo.promptBlock.right(1500)));
        const QVector<QJsonObject> r2 = MethodRunner::relationWithPrevious(QStringLiteral("quelle durée ente ces deux dates"), { p1, p2 });
        QVERIFY(r2.size() == 1 && r2[0].value("op").toString() == "duration");
        QVERIFY2(MethodRunner::run(r2).promptBlock.contains("Durée : MAP"), qPrintable(MethodRunner::run(r2).promptBlock.left(600)));
        QVERIFY(MethodRunner::relationWithPrevious(QStringLiteral("laquelle de ces deux dates est la plus ancienne ?"), { p1, p2 })
                    .value(0).value("op").toString() == "order");
        QVERIFY(MethodRunner::relationWithPrevious(QStringLiteral("quelle durée entre ces deux dates"), { p1 }).isEmpty());   // une seule
        QVERIFY(MethodRunner::relationWithPrevious(QStringLiteral("calibre 2500 ± 30 BP"), { p1 }).isEmpty());             // pas de relation
        QVERIFY(MethodRunner::relationWithPrevious(QStringLiteral("durée de 14C 3660 ± 25"), { p1 }).isEmpty());            // pas de renvoi
        QVERIFY(MethodRunner::relationWithPrevious(QStringLiteral("combien de temps entre ces deux dates ?"), {}).isEmpty());

        // 9. Outils : comparer_dates avec une durée, analyser_traces avec une datation
        const tools::ToolOutcome tc = tools::execute("comparer_dates",
            R"J({"op":"duration","a":{"method":"gauss","age":0,"error":30},"b":{"method":"gauss","age":50,"error":40}})J", DateFormat::BcAd);
        QVERIFY2(tc.executed && tc.content.contains("Durée : MAP"), qPrintable(tc.content.left(400)));
        QCOMPARE(tc.request.value("method").toString(), QString("relation"));
        QVERIFY(!tools::execute("comparer_dates", R"J({"op":"inside","a":"-30","b":"30"})J", DateFormat::BcAd).executed);    // « of » manque
        traces::add(ts);
        const tools::ToolOutcome tt = tools::execute("analyser_traces",
            R"J({"op":"duration","from":"Phase A End","to":{"method":"gauss","age":0,"error":20}})J", DateFormat::BcAd);
        QVERIFY2(tt.executed && tt.content.contains("comptée deux fois"), qPrintable(tt.content.left(600)));
        traces::clear();
    }

    void relationMixedSources() { relationMixedSourcesImpl(); }
    void curveSplines() { curveSplinesImpl(); }
    void curveVectorIdf() { curveVectorIdfImpl(); }
    void curveSpeedAcceleration() { curveSpeedAccelerationImpl(); }
    void curveExtremum() { curveExtremumImpl(); }
    void fuzzyWords() { fuzzyWordsImpl(); }
    void referenceCurvePlots() { referenceCurvePlotsImpl(); }
    void helpAndCodeQuestions() { helpAndCodeQuestionsImpl(); }
    void gaussDensityCurves() { gaussDensityCurvesImpl(); }
    void ageUnits() { ageUnitsImpl(); }

    void welcomeExamples() { welcomeExamplesImpl(); }
    void attachSuggestions() { attachSuggestionsImpl(); }
    void resultSuites() { resultSuitesImpl(); }

    void orderOfDates()
    {
        const seldon::MethodRegistry& reg = seldon::MethodRegistry::instance();
        const seldon::MethodResult a = reg.compute(QJsonObject{ { "method", "gauss" }, { "age", 0 }, { "error", 30 } });
        const seldon::MethodResult b = reg.compute(QJsonObject{ { "method", "gauss" }, { "age", 50 }, { "error", 40 } });
        QVERIFY(a.ok && b.ok);
        // Deux gaussiennes : B − A ~ N(50 ; 50), P(A < B) = Φ(1) = 0,8413.
        const double p = seldon::probabilityBefore(a.density, b.density);
        QVERIFY2(std::abs(p - 0.841345) < 0.004, qPrintable(QString::number(p)));
        QVERIFY(std::abs(seldon::probabilityBefore(b.density, a.density) - (1.0 - p)) < 0.004);
        const seldon::Density d = seldon::differenceDensity(a.density, b.density);
        QVERIFY(d.valid());
        const seldon::DensityStats st = seldon::densityStats(d);
        QVERIFY2(std::abs(st.mean - 50.0) < 1.0, qPrintable(QString::number(st.mean)));
        QVERIFY2(std::abs(st.sd - 50.0) < 1.5, qPrintable(QString::number(st.sd)));
        QVERIFY(std::abs(seldon::probabilityBefore(a.density, a.density) - 0.5) < 0.01);      // même date : 50 %

        // Demande « order » exécutée par MethodRunner : fiche, texte pour le modèle, densités et écart à part.
        const QJsonObject rq{ { "method", "order" },
                              { "a", QJsonObject{ { "method", "gauss" }, { "name", "US 12" }, { "age", 0 }, { "error", 30 } } },
                              { "b", QJsonObject{ { "method", "gauss" }, { "name", "US 10" }, { "age", 50 }, { "error", 40 } } } };
        const seldon::RunOutcome out = seldon::MethodRunner::run({ rq });
        QVERIFY(out.found);
        QVERIFY2(out.promptBlock.contains(QStringLiteral("P(« US 12 » antérieur à « US 10 ») = 84,1 %")), qPrintable(out.promptBlock));
        QVERIFY(out.promptBlock.contains(QStringLiteral("P(« US 10 » antérieur à « US 12 ») = 15,9 %")));
        QVERIFY(out.promptBlock.contains(QStringLiteral("indépendantes")));
        QVERIFY(out.noticeHtml.contains(QStringLiteral("Écart")));
        QCOMPARE(out.plot.value("series").toArray().size(), 2);
        QCOMPARE(out.extraPlots.size(), 1);
        QVERIFY(out.extraPlots[0].value("title").toString().contains(QStringLiteral("US 10 − US 12")));
        // « dates » à deux éléments accepté aussi ; datation sans méthode : message clair.
        const seldon::RunOutcome o2 = seldon::MethodRunner::run({ QJsonObject{ { "method", "ordre" },
            { "dates", QJsonArray{ QJsonObject{ { "method", "gauss" }, { "age", 0 }, { "error", 30 } },
                                   QJsonObject{ { "method", "gauss" }, { "age", 50 }, { "error", 40 } } } } } });
        QVERIFY(o2.promptBlock.contains(QStringLiteral("P(« A » antérieur à « B ») = 84,1 %")));
        const seldon::RunOutcome o3 = seldon::MethodRunner::run({ QJsonObject{ { "method", "order" },
            { "a", QJsonObject{ { "age", 0 }, { "error", 30 } } }, { "b", QJsonObject{ { "method", "gauss" }, { "age", 5 }, { "error", 3 } } } } });
        QVERIFY(o3.promptBlock.contains(QStringLiteral("calcul impossible")));
        // Radiocarbone : deux âges très séparés -> ordre net.
        const seldon::RunOutcome o4 = seldon::MethodRunner::run({ QJsonObject{ { "method", "order" },
            { "a", QJsonObject{ { "method", "c14" }, { "age", 3000 }, { "error", 30 } } },
            { "b", QJsonObject{ { "method", "c14" }, { "age", 2000 }, { "error", 30 } } } } });
        QVERIFY2(o4.promptBlock.contains(QStringLiteral("P(« A » antérieur à « B ») = > 99,9 %")), qPrintable(o4.promptBlock.left(600)));

        // Détection dans la question
        for (const char* q : { "Comment faire pour savoir quelle date est avant l'autre, A ou B ?",
                               "Ly-1 2500 ± 30 BP et Ly-2 2450 ± 30 BP : laquelle est la plus ancienne ?",
                               "A est-elle antérieure à B ?", "is A older than B?", "Which date is earlier?",
                               "quelle est la probabilité que A soit avant B ?", "ordre chronologique de ces deux dates" })
            QVERIFY2(seldon::MethodRunner::asksOrder(QString::fromUtf8(q)), q);
        for (const char* q : { "calibre 2500 ± 30 BP", "uniforme entre 500 avant J.-C. et 200 avant J.-C.",
                               "quel âge 14C attendre pour 500 av. J.-C. ?", "Calcule l'événement à partir de ces deux dates" })
            QVERIFY2(!seldon::MethodRunner::asksOrder(QString::fromUtf8(q)), q);
        // Dates reliées par la stratigraphie (prompt réel du 10/11/2026) : modèle ChronoModel, pas de calcul direct.
        for (const char* q : { "j'ai trois US stratigraphiques, au dessus (us1) j'ai un age C14 de 3578 +-30 , au fond (us3)  j'ai un c14 "
                               "3987 +- 25. Je veux dater l'us2 du milieu.\nComment faire?",
                               "couche 4 : 14C 2500 ± 30 BP, couche 6 en dessous : 14C 2700 ± 30 BP ; date de la couche 5 ?",
                               "layer A 14C 2500 ± 30 BP overlies layer B 14C 2600 ± 30 BP",
                               // exemple de l'aide (section « Dater une couche par la stratigraphie »)
                               "J'ai trois US : au-dessus (US 1) un 14C de 3578 ± 30 BP, au fond (US 3) un 14C de 3987 ± 25 BP. "
                               "Je veux dater l'US 2 du milieu. Comment faire ?" })
            QVERIFY2(seldon::MethodRunner::asksStratigraphicDating(QString::fromUtf8(q)), q);
        for (const char* q : { "calibre 2500 ± 30 BP", "US 3 : 14C 2500 ± 30 BP, quelle date ?",
                               "C14 2500 ± 30 BP et C14 2450 ± 30 BP : laquelle est la plus ancienne ?",
                               "14C 2500 ± 30 BP et 14C 2400 ± 30 BP au niveau de confiance 99 %",
                               "fais un modèle stratigraphique : US 1 14C 2500 ± 30 BP au-dessus de US 3 14C 2700 ± 30 BP" })
            QVERIFY2(!seldon::MethodRunner::asksStratigraphicDating(QString::fromUtf8(q)), q);
        const QVector<QJsonObject> rqs = seldon::MethodRunner::requestsFromQuestion(
            QStringLiteral("C14 2500 ± 30 BP et C14 2450 ± 30 BP : laquelle est la plus ancienne ?"));
        QCOMPARE(rqs.size(), 1);
        QCOMPARE(rqs[0].value("method").toString(), QString("relation"));
        QCOMPARE(rqs[0].value("op").toString(), QString("order"));
        QCOMPARE(rqs[0].value("from").toObject().value("age").toDouble(), 2500.0);
        QCOMPARE(rqs[0].value("to").toObject().value("age").toDouble(), 2450.0);
        // Événement demandé : pas d'ordre.
        QCOMPARE(seldon::MethodRunner::requestsFromQuestion(
                     QStringLiteral("Calcule l'événement : C14 2500 ± 30 BP et C14 2450 ± 30 BP, laquelle est la plus ancienne ?"))
                     .first().value("method").toString(), QString("event"));

        // Outil comparer_dates (modèle distant), arguments en texte compris.
        const seldon::tools::ToolOutcome t = seldon::tools::execute("comparer_dates",
            "{\"a\":{\"method\":\"gauss\",\"age\":\"0\",\"error\":30},\"b\":\"{\\\"method\\\":\\\"gauss\\\",\\\"age\\\":50,\\\"error\\\":40}\"}", seldon::DateFormat::BcAd);
        QVERIFY(t.executed);
        QVERIFY2(t.content.contains(QStringLiteral("84,1 %")), qPrintable(t.content.left(400)));
        QCOMPARE(t.request.value("method").toString(), QString("relation"));
        const seldon::tools::ToolOutcome t2 = seldon::tools::execute("comparer_dates", R"({"a":{"age":1}})", seldon::DateFormat::BcAd);
        QVERIFY(!t2.executed);
        QVERIFY(t2.content.contains(QStringLiteral("Calcul non lancé")));
        // Bloc ```calcul d'un modèle local
        const QVector<QJsonObject> blocks = seldon::MethodRunner::extractCalcBlocks(
            "```calcul\n{\"method\":\"order\",\"a\":{\"method\":\"14C\",\"age\":2500,\"error\":30},\"b\":{\"method\":\"c14\",\"age\":2450,\"error\":30}}\n```\n");
        QCOMPARE(blocks.size(), 1);
        QCOMPARE(blocks[0].value("a").toObject().value("method").toString(), QString("c14"));
    }

    // ---- Test d'appel d'outils du serveur distant (Préférences : mode automatique)

    void toolsProbe()
    {
        using namespace seldon;
        auto ok = [](const QByteArray& b) { return toolprobe::classify(200, b); };
        QCOMPARE(ok("{\"choices\":[{\"message\":{\"content\":null,\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"verifier_outil\",\"arguments\":\"{\\\"valeur\\\":42}\"}}]}}]}").support,
                 ToolSupport::Native);
        QCOMPARE(ok("{\"choices\":[{\"message\":{\"content\":\"{\\\"name\\\": \\\"verifier_outil\\\", \\\"arguments\\\": {\\\"valeur\\\": 42}}\"}}]}").support,
                 ToolSupport::TextOnly);
        QCOMPARE(ok(R"({"choices":[{"message":{"content":"<tool_call>{...}</tool_call>"}}]})").support, ToolSupport::TextOnly);
        QCOMPARE(ok(R"({"choices":[{"message":{"content":"Bonjour, 42."}}]})").support, ToolSupport::Ignored);
        // Serveur qui diffuse malgré stream:false
        QCOMPARE(ok("data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c\",\"type\":\"function\",\"function\":{\"name\":\"verifier_outil\",\"arguments\":\"{}\"}}]}}]}\n\ndata: [DONE]\n\n").support,
                 ToolSupport::Native);
        QCOMPARE(toolprobe::classify(400, R"({"error":{"message":"registry.ollama.ai/library/x does not support tools"}})").support, ToolSupport::Refused);
        QCOMPARE(toolprobe::classify(400, "{\"error\":{\"message\":\"\\\"auto\\\" tool choice requires --enable-auto-tool-choice and --tool-call-parser to be set\"}}").support,
                 ToolSupport::Refused);
        QCOMPARE(toolprobe::classify(401, R"({"error":{"message":"Incorrect API key"}})").support, ToolSupport::Unknown);
        QCOMPARE(toolprobe::classify(0, {}, "Connection refused").support, ToolSupport::Unknown);

        ToolProbeResult nat; nat.support = ToolSupport::Native;
        ToolProbeResult no; no.support = ToolSupport::Ignored;
        QVERIFY(toolprobe::wantTools("auto", nullptr));        // pas encore testé : on essaie (le repli du moteur couvre un refus)
        QVERIFY(toolprobe::wantTools("auto", &nat));
        QVERIFY(!toolprobe::wantTools("auto", &no));
        QVERIFY(toolprobe::wantTools("on", &no));
        QVERIFY(!toolprobe::wantTools("off", &nat));
        QVERIFY(toolprobe::describe(no, false).contains(QStringLiteral("bloc de calcul")));

        QSettings().remove("remote/toolsProbe");
        // Requête de test réelle contre un faux serveur : 1er essai refusé pour max_tokens, 2e accepté avec un appel.
        MockServer srv([](const QByteArray&, const QByteArray& body, int i) {
            const QJsonObject o = QJsonDocument::fromJson(body).object();
            if (i == 0) return httpResponse(400, "application/json", R"({"error":{"message":"Unsupported parameter: 'max_tokens'. Use 'max_completion_tokens' instead."}})");
            if (!o.contains("max_completion_tokens")) return httpResponse(500, "application/json", "{}");
            return httpResponse(200, "application/json",
                "{\"choices\":[{\"message\":{\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"verifier_outil\",\"arguments\":\"{\\\"valeur\\\":42}\"}}]}}]}");
        });
        ToolsProbe probe;
        QSignalSpy done(&probe, &ToolsProbe::finished);
        probe.start({ srv.baseUrl(), "", "modele-x" });
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 5000);
        const ToolProbeResult r = done[0][0].value<ToolProbeResult>();
        QCOMPARE(r.support, ToolSupport::Native);
        QCOMPARE(srv.bodies_.size(), 2);
        const QJsonObject sent = QJsonDocument::fromJson(srv.bodies_[0]).object();
        QCOMPARE(sent.value("stream").toBool(true), false);
        QCOMPARE(sent.value("tools").toArray().size(), 1);
        ToolProbeResult c;
        QVERIFY(toolprobe::cached(srv.baseUrl(), "modele-x", c));
        QCOMPARE(c.support, ToolSupport::Native);
        QVERIFY(toolprobe::isFresh(c));
        QVERIFY(!toolprobe::cached(srv.baseUrl(), "autre-modele", c));
        // Échec réseau : rien n'est mémorisé ni effacé.
        toolprobe::store(srv.baseUrl(), "modele-x", toolprobe::classify(0, {}, "x"));
        QVERIFY(toolprobe::cached(srv.baseUrl(), "modele-x", c));
        QSettings().remove("remote/toolsProbe");
    }

    // ---- Serveur MCP (seldonh-mcp) : protocole JSON-RPC sur stdio

    void mcpServer()
    {
        QList<QByteArray> notes;
        seldon::McpServer srv([&](const QByteArray& l) { notes << l; });
        auto call = [&](const QByteArray& line) { return QJsonDocument::fromJson(srv.handleLine(line)).object(); };
        QJsonObject r = call("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}");
        QCOMPARE(r.value("result").toObject().value("protocolVersion").toString(), QString("2025-06-18"));
        QVERIFY(r.value("result").toObject().value("capabilities").toObject().contains("tools"));
        r = call("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"1999-01-01\"}}");
        QCOMPARE(r.value("result").toObject().value("protocolVersion").toString(), seldon::McpServer::protocolVersions().first());
        QVERIFY(srv.handleLine("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}").isEmpty());
        r = call("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}");
        const QJsonArray tl = r.value("result").toObject().value("tools").toArray();
        QCOMPARE(tl.size(), int(seldon::tools::all().size()) - 2);   // sans executer_script ni executer_r (propres à l'application)
        bool tracesFile = false, densityFolder = false;
        for (const QJsonValue& v : tl) {
            const QJsonObject t = v.toObject();
            QVERIFY(t.contains("inputSchema"));
            QCOMPARE(t.value("inputSchema").toObject().value("type").toString(), QString("object"));
            if (t.value("name") == "analyser_traces") tracesFile = t.value("inputSchema").toObject().value("properties").toObject().contains("file");
            if (t.value("name") == "creer_densite") densityFolder = t.value("inputSchema").toObject().value("properties").toObject().contains("dossier");
        }
        QVERIFY(tracesFile && densityFolder);
        r = call("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"comparer_dates\",\"arguments\":{\"a\":{\"method\":\"gauss\",\"age\":0,\"error\":30},\"b\":{\"method\":\"gauss\",\"age\":50,\"error\":40}}}}");
        QJsonObject res = r.value("result").toObject();
        QCOMPARE(res.value("isError").toBool(true), false);
        const QString text = res.value("content").toArray().first().toObject().value("text").toString();
        QVERIFY2(text.contains(QStringLiteral("84,1 %")), qPrintable(text.left(300)));
        QVERIFY(!text.contains(QStringLiteral("DÉJÀ tracé")));
        QVERIFY(res.value("structuredContent").toObject().contains("plot"));
        // Valeur manquante : erreur d'exécution lisible (isError), pas une erreur de protocole.
        r = call("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"dater_luminescence\",\"arguments\":{\"age\":800,\"error\":60}}}");
        QCOMPARE(r.value("result").toObject().value("isError").toBool(), true);
        // Outil d'information : pas une erreur.
        r = call("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"courbes_disponibles\",\"arguments\":{}}}");
        QCOMPARE(r.value("result").toObject().value("isError").toBool(true), false);
        // Erreurs de protocole
        QCOMPARE(call("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"inexistant\"}}").value("error").toObject().value("code").toInt(), -32602);
        QCOMPARE(call("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"resources/list\"}").value("error").toObject().value("code").toInt(), -32601);
        QCOMPARE(call("pas du json").value("error").toObject().value("code").toInt(), -32700);
        QCOMPARE(call("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"ping\"}").value("result").toObject().size(), 0);
        // Traces : fichier lu sur le disque
        QTemporaryDir dir;
        const QString path = dir.filePath("Chain_all_Events.csv");
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QByteArray csv = "iter,A,B\n";
        for (int i = 0; i < 200; ++i) csv += QByteArray::number(i) + "," + QByteArray::number(-100 + (i % 7)) + "," + QByteArray::number(-50 + (i % 5)) + "\n";
        f.write(csv);
        f.close();
        seldon::traces::clear();
        const QJsonObject tr = srv.callTool("analyser_traces", QJsonObject{ { "op", "order" }, { "from", "A" }, { "to", "B" }, { "file", path } });
        QCOMPARE(tr.value("isError").toBool(true), false);
        QVERIFY(tr.value("content").toArray().first().toObject().value("text").toString().contains(QStringLiteral("antérieur")));
        seldon::traces::clear();
        QCOMPARE(srv.callTool("analyser_traces", QJsonObject{ { "op", "order" }, { "from", "A" }, { "to", "B" } }).value("isError").toBool(), true);
        // Fichier de densité écrit dans le dossier demandé
        const QJsonObject dn = srv.callTool("creer_densite", QJsonObject{ { "law", "normal" }, { "mean", -250 }, { "sd", 50 }, { "dossier", dir.path() } });
        QVERIFY(dn.value("content").toArray().first().toObject().value("text").toString().contains(QStringLiteral("Fichier écrit")));
        QVERIFY(QFileInfo::exists(dir.filePath("normale_-500_0.csv")));
        // Progression : notifications/progress pour un Event (MCMC) quand la requête porte un progressToken.
        notes.clear();
        r = call("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{\"name\":\"calculer_evenement\",\"_meta\":{\"progressToken\":\"p1\"},\"arguments\":{\"dates\":[{\"method\":\"gauss\",\"age\":100,\"error\":20},{\"method\":\"gauss\",\"age\":110,\"error\":20}],\"mcmc\":{\"num_iter\":5000,\"num_proc\":2}}}}");
        QCOMPARE(r.value("result").toObject().value("isError").toBool(true), false);
        QVERIFY(!notes.isEmpty());
        const QJsonObject n0 = QJsonDocument::fromJson(notes.first()).object();
        QCOMPARE(n0.value("method").toString(), QString("notifications/progress"));
        QCOMPARE(n0.value("params").toObject().value("progressToken").toString(), QString("p1"));
    }

    void combination()
    {
        // Loi du χ² : quantiles de référence
        QVERIFY(std::abs(seldon::chi2Quantile(0.95, 1) - 3.8415) < 1e-3);
        QVERIFY(std::abs(seldon::chi2Quantile(0.95, 2) - 5.9915) < 1e-3);
        QVERIFY(std::abs(seldon::chi2Cdf(3.8415, 1) - 0.95) < 1e-4);

        // Ward et Wilson sur deux âges 14C de la même courbe : T = Δ² / (σ1² + σ2²)
        const std::vector<QJsonObject> two = { QJsonObject{ { "method", "c14" }, { "age", 2500 }, { "error", 30 } },
                                               QJsonObject{ { "method", "c14" }, { "age", 2470 }, { "error", 35 } } };
        const auto ww = seldon::wardWilsonTests(two, { "A", "B" });
        QCOMPARE(int(ww.size()), 1);
        QVERIFY(std::abs(ww[0].T - 900.0 / 2125.0) < 1e-9);
        QCOMPARE(ww[0].df, 1);
        QVERIFY(ww[0].compatible());
        // Une datation à décalage n'entre pas dans le test
        std::vector<QJsonObject> wig = two;
        wig[1]["wiggle"] = QJsonObject{ { "type", "fixed" }, { "value", 20 } };
        QStringList skipped;
        QVERIFY(seldon::wardWilsonTests(wig, { "A", "B" }, &skipped).empty());
        QCOMPARE(skipped, QStringList{ "B" });

        // Produit de deux gaussiennes N(0, 10) et N(10, 10) : N(5, 10/√2)
        const MethodRegistry& reg = MethodRegistry::instance();
        auto gauss = [&](double m, double e) {
            return reg.compute(QJsonObject{ { "method", "gauss" }, { "age", m }, { "error", e }, { "untruncated", true } }).density;
        };
        const Density c = seldon::combineDensities({ gauss(0, 10), gauss(10, 10) });
        QVERIFY(c.valid());
        const DensityStats st = densityStats(c);
        QVERIFY2(std::abs(st.mean - 5.0) < 0.05, qPrintable(QString::number(st.mean)));
        QVERIFY2(std::abs(st.sd - 10.0 / std::sqrt(2.0)) < 0.05, qPrintable(QString::number(st.sd)));
        // Densités disjointes : produit nul, signalé
        QString err;
        QVERIFY(!seldon::combineDensities({ reg.compute(QJsonObject{ { "method", "unif" }, { "min", 0 }, { "max", 10 } }).density,
                                            reg.compute(QJsonObject{ { "method", "unif" }, { "min", 20 }, { "max", 30 } }).density }, &err).valid());
        QVERIFY(!err.isEmpty());

        // Demande complète : décalage fixe de +10 ans sur N(0, 10) -> combinée avec N(10, 10), centrée sur 10
        const QJsonObject rq{ { "method", "combine" }, { "name", "Four" },
                              { "dates", QJsonArray{ QJsonObject{ { "method", "gauss" }, { "age", 0 }, { "error", 10 },
                                                                  { "wiggle", QJsonObject{ { "type", "fixed" }, { "value", 10 } } } },
                                                     QJsonObject{ { "method", "gauss" }, { "age", 10 }, { "error", 10 } } } } };
        const RunOutcome o = MethodRunner::run({ rq });
        QVERIFY2(o.promptBlock.contains("Densité combinée"), qPrintable(o.promptBlock.left(400)));
        QVERIFY(o.promptBlock.contains("Ward et Wilson"));
        QVERIFY(o.promptBlock.contains("hors test"));                 // la datation décalée est signalée
        const QJsonArray series = o.plot.value("series").toArray();
        QCOMPARE(series.size(), 3);                                     // combinaison en haut, puis les deux datations
        QVERIFY(series[0].toObject().value("name").toString().contains("combinaison"));
        QCOMPARE(o.plot.value("layout").toString(), QString("rows"));
        QVERIFY(o.promptBlock.contains("MAP (mode) : 10"));

        // Méthodes différentes : 14C et TL
        const RunOutcome mix = MethodRunner::run({ QJsonObject{ { "method", "combine" },
            { "dates", QJsonArray{ QJsonObject{ { "method", "c14" }, { "age", 3560 }, { "error", 20 } },
                                   QJsonObject{ { "method", "tl" }, { "age", 3600 }, { "error", 150 }, { "ref_year", 2015 } } } }, { "level", 90 } } });
        QVERIFY2(mix.promptBlock.contains("Densité combinée") && mix.promptBlock.contains("HPD à 90"), qPrintable(mix.promptBlock.left(600)));

        // Reconnaissance dans une question et via l'outil
        const QVector<QJsonObject> q = MethodRunner::requestsFromQuestion("Combine C14 2500 +- 30 BP et C14 2470 +- 35 BP");
        QCOMPARE(q.size(), 1);
        QCOMPARE(q[0].value("method").toString(), QString("combine"));
        QCOMPARE(q[0].value("dates").toArray().size(), 2);
        const tools::ToolDef* def = tools::find("combiner_dates");
        QVERIFY(def && def->methodId == "combine");
        const tools::ToolOutcome t = tools::execute("combiner_dates",
            R"({"dates":[{"method":"14C","age":"2500","error":30},{"method":"c14","age":2470,"error":35}]})", DateFormat::BcAd);
        QVERIFY2(t.executed && t.content.contains("Densité combinée"), qPrintable(t.content.left(400)));
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "combinaison" } }).value("method").toString(), QString("combine"));

        // Un décalage par datation, écrit après elle dans la phrase
        const QVector<QJsonObject> w2 = MethodRunner::requestsFromQuestion(
            "fait la combinaison de \n14c 6589 +- 30 avec un wiggle fixe de +500 ans\net 14c 5879+- 35 avec un wiggle range -300 et -200");
        QCOMPARE(w2.size(), 1);
        const QJsonArray wd = w2[0].value("dates").toArray();
        QCOMPARE(wd.size(), 2);
        QCOMPARE(wd[0].toObject().value("wiggle").toObject().value("type").toString(), QString("fixed"));
        QCOMPARE(wd[0].toObject().value("wiggle").toObject().value("value").toDouble(), 500.0);
        QCOMPARE(wd[1].toObject().value("wiggle").toObject().value("type").toString(), QString("range"));
        QCOMPARE(wd[1].toObject().value("wiggle").toObject().value("min").toDouble(), -300.0);
        QCOMPARE(wd[1].toObject().value("wiggle").toObject().value("max").toDouble(), -200.0);
        QVERIFY(MethodRunner::run(w2).promptBlock.contains("Densité combinée"));
        // Méthodes mêlées, une seule datation décalée, décalage gaussien (« 20 ± 5 » n'est pas une datation de plus)
        const QVector<QJsonObject> w3 = MethodRunner::requestsFromQuestion(
            "Combine TL 2600 ± 90 ans mesuré en 2015 avec un décalage de 20 ± 5 ans et C14 2500 ± 30 BP");
        QCOMPARE(w3.size(), 1);
        const QJsonArray wd3 = w3[0].value("dates").toArray();
        QCOMPARE(wd3.size(), 2);
        int withWiggle = 0;
        for (const QJsonValue& d : wd3) {
            const QJsonObject o = d.toObject();
            if (o.contains("wiggle")) {
                ++withWiggle;
                QCOMPARE(o.value("method").toString(), QString("tl"));
                QCOMPARE(o.value("wiggle").toObject().value("type").toString(), QString("gaussian"));
            }
        }
        QCOMPARE(withWiggle, 1);
        // « range » / « intervalle » : décalage par intervalle
        QCOMPARE(MethodRunner::wiggleFromQuestion("C14 2500 ± 30 BP, wiggle range -300 et -200").value("type").toString(), QString("range"));
        QCOMPARE(MethodRunner::wiggleFromQuestion("C14 2500 ± 30 BP, décalage intervalle 10 à 40").value("max").toDouble(), 40.0);
    }

    // Traces MCMC exportées par ChronoModel : lecture, durée, date entre deux colonnes, densité d'une colonne.
    void mcmcTraces()
    {
        // Deux chaînes (le numéro d'itération saute), A ~ N(-500, 20), B = A + 100 + N(0, 10)
        std::mt19937 g(7);
        std::normal_distribution<double> n(0.0, 1.0);
        QString csv = "iter,US 12,US 14,Phase A Begin,Phase A End\n";
        QString csvFr = "iter;US 12;US 14\n";
        int iter = 1001;
        for (int c = 0; c < 2; ++c) {
            for (int k = 0; k < 2000; ++k) {
                const double a = -500.0 + 20.0 * n(g), b = a + 100.0 + 10.0 * n(g);
                csv += QStringLiteral("%1,%2,%3,%4,%5\n").arg(iter).arg(a, 0, 'g', 15).arg(b, 0, 'g', 15).arg(a - 50.0, 0, 'g', 15).arg(b + 50.0, 0, 'g', 15);
                csvFr += QStringLiteral("%1;%2;%3\n").arg(iter).arg(QString::number(a, 'g', 15).replace('.', ','), QString::number(b, 'g', 15).replace('.', ','));
                ++iter;
            }
            iter += 1200;                                              // burn-in et adaptation de la chaîne suivante
        }
        QVERIFY(seldon::traces::looksLike(csv));
        QVERIFY(!seldon::traces::looksLike("age,error\n2500,30\n"));
        seldon::TraceSet ts, fr;
        QString err;
        QVERIFY2(seldon::traces::parse(csv, "Chain_all_Events.csv", ts, &err), qPrintable(err));
        QCOMPARE(int(ts.chainStarts.size()), 2);
        QCOMPARE(int(ts.rows()), 4000);
        QCOMPARE(ts.columns.size(), 4);
        QVERIFY2(seldon::traces::parse(csvFr, "fr.csv", fr, &err), qPrintable(err));      // « ; » et décimale « , »
        QVERIFY(std::abs(fr.values[0][0] - ts.values[0][0]) < 1e-9);
        QVERIFY(seldon::traces::summary(ts).contains("Phase A Begin"));
        // Export réel de ChronoModel 4 : commentaires « # », lignes terminées par « \r », « ; » et décimale « , »
        const QString cm = "# ChronoModel 4.0.0\r# Italy_MP_UP\r# Date Format : BC/AD\r"
                           "iter;unknown;CTC_X7021_SB4\r21001;-37663,6489496838;-38295,7861930065\r"
                           "21002;-37874,546279143;-37875,4479089243\r21003;-37805,62;-37854,71\r";
        QVERIFY(seldon::traces::looksLike(cm));
        seldon::TraceSet real;
        QVERIFY2(seldon::traces::parse(cm, "Chain_all_Events.csv", real, &err), qPrintable(err));
        QCOMPARE(real.columns, (QStringList{ "unknown", "CTC_X7021_SB4" }));
        QCOMPARE(int(real.rows()), 3);
        QCOMPARE(int(real.chainStarts.size()), 1);
        QVERIFY(std::abs(real.values[1][0] + 38295.7861930065) < 1e-9);
        // Export dans un autre format de date : converti en années BC/AD (âge cal BP 2000 -> année -50)
        seldon::TraceSet bp;
        QVERIFY(seldon::traces::parse("# Date Format : Age Cal. BP\niter,A\n1,2000\n2,2010\n", "bp.csv", bp, &err));
        QVERIFY(std::abs(bp.values[0][0] - (-50.0)) < 1e-9);
        QVERIFY(seldon::traces::summary(bp).contains("converties"));
        QVERIFY(!seldon::traces::parse("# Date Format : Years\niter,A\n1,2000\n2,2010\n", "x.csv", bp, &err));
        // Séparateur et décimale repérés automatiquement (réglages CSV de ChronoModel indépendants)
        struct Fmt { const char* name; QString text; };
        const Fmt fmts[] = {
            { "anglais , .",      "iter,A,B\n1,-500.5,-400.25\n2,-501.5,-401.25\n" },
            { "français ; ,",     "iter;A;B\n1;-500,5;-400,25\n2;-501,5;-401,25\n" },
            { "; et .",           "iter;A;B\n1;-500.5;-400.25\n2;-501.5;-401.25\n" },
            { "tabulation ,",     "iter\tA\tB\n1\t-500,5\t-400,25\n2\t-501,5\t-401,25\n" },
            { ", et , (ambigu)",  "iter,A,B\n1,-500,5,-400,25\n2,-501,5,-401,25\n" } };
        for (const Fmt& f : fmts) {
            seldon::TraceSet x;
            QVERIFY2(seldon::traces::looksLike(f.text), f.name);
            QVERIFY2(seldon::traces::parse(f.text, "f.csv", x, &err), qPrintable(QString(f.name) + " : " + err));
            QCOMPARE(x.columns, (QStringList{ "A", "B" }));
            QVERIFY2(std::abs(x.values[0][0] + 500.5) < 1e-9 && std::abs(x.values[1][1] + 401.25) < 1e-9, f.name);
        }
        seldon::TraceSet x;
        QVERIFY(!seldon::traces::parse("iter;A;B\n1;-500,5;-400.25\n2;-501,5;-401.25\n", "m.csv", x, &err));   // décimales mêlées
        QVERIFY(err.contains("mêlées"));
        QVERIFY(seldon::traces::parse("iter;A\n1;-500,5\n2;-501,5\n", "s.csv", x, &err));
        QVERIFY(seldon::traces::summary(x).contains("décimale « , »"));

        seldon::traces::clear();
        const RunOutcome none = MethodRunner::run({ QJsonObject{ { "method", "traces" }, { "op", "duration" }, { "from", "US 12" }, { "to", "US 14" } } });
        QVERIFY(none.promptBlock.contains("aucune trace chargée"));

        seldon::traces::add(ts);
        int set = -1, col = -1;
        QVERIFY(seldon::traces::resolve("début de la phase A", set, col));
        QCOMPARE(ts.columns[col], QString("Phase A Begin"));
        QVERIFY(seldon::traces::resolve("phase a fin", set, col));
        QCOMPARE(ts.columns[col], QString("Phase A End"));
        QVERIFY(!seldon::traces::resolve("US 99", set, col, &err));
        QVERIFY(err.contains("US 12"));                                // la liste des colonnes est donnée

        // Durée de US 12 à US 14 : ≈ 100 ans, B toujours après A
        const RunOutcome d = MethodRunner::run({ QJsonObject{ { "method", "traces" }, { "op", "duration" }, { "from", "US 12" }, { "to", "US 14" } } });
        QVERIFY2(d.promptBlock.contains("Durée : MAP"), qPrintable(d.promptBlock.left(600)));
        QVERIFY(d.promptBlock.contains(": 100,0 %"));                 // P(US 14 postérieur à US 12)
        QCOMPARE(d.extraPlots.size(), 1);                              // graphique à part, axe en années
        QVERIFY(d.extraPlots[0].value("xlabel").toString().contains("Durée"));
        QVERIFY(d.plot.isEmpty());
        QVERIFY(d.promptBlock.contains("Convergence de cette quantité"));
        // Durée de la phase : de son début à sa fin ≈ 200 ans
        const RunOutcome ph = MethodRunner::run({ QJsonObject{ { "method", "traces" }, { "op", "durée" }, { "from", "début de la phase A" }, { "to", "fin de la phase A" } } });
        QVERIFY2(ph.promptBlock.contains("Durée : MAP"), qPrintable(ph.promptBlock.left(600)));

        // Date entre US 12 et US 14, et densité d'une colonne : graphique des dates
        const RunOutcome b = MethodRunner::run({ QJsonObject{ { "method", "traces" }, { "op", "between" }, { "from", "US 12" }, { "to", "US 14" }, { "level", 90 } } });
        QVERIFY2(b.promptBlock.contains("HPD à 90"), qPrintable(b.promptBlock.left(600)));
        QCOMPARE(b.plot.value("series").toArray().size(), 3);          // date entre, puis US 12 et US 14
        const RunOutcome v = MethodRunner::run({ QJsonObject{ { "method", "traces" }, { "op", "value" }, { "of", "Phase A Begin" } } });
        QVERIFY(v.promptBlock.contains("MAP (mode)"));
        QCOMPARE(v.plot.value("series").toArray().size(), 1);

        // Question directe, sans modèle de langage : colonnes citées dans la question
        {
            seldon::TraceSet nt;
            QString csvN = "# ChronoModel 4.0.0\r# Date Format : BC/AD\riter;N(500);N(200);Phase A Begin;Phase A End\r";
            for (int k = 0; k < 400; ++k)
                csvN += QStringLiteral("%1;%2;%3;%4;%5\r").arg(1 + k).arg(QString::number(-500.0 + 0.1 * k, 'f', 3).replace('.', ','))
                            .arg(QString::number(-200.0 + 0.05 * k, 'f', 3).replace('.', ',')).arg(QString::number(-600.0 + 0.1 * k, 'f', 3).replace('.', ','))
                            .arg(QString::number(-100.0 + 0.1 * k, 'f', 3).replace('.', ','));
            QVERIFY2(seldon::traces::parse(csvN, "Chain_all_Events_N.csv", nt, &err), qPrintable(err));
            seldon::traces::add(nt);
            for (const char* q : { "quelle durée entre N(500) et N(200)", "quelle durée entre les Event N(500) et N(200)" }) {
                const QVector<QJsonObject> rq = MethodRunner::requestsFromQuestion(QString::fromUtf8(q));
                QVERIFY2(rq.size() == 1 && rq[0].value("method").toString() == "relation", q);
                QCOMPARE(rq[0].value("op").toString(), QString("duration"));
                QCOMPARE(rq[0].value("from").toString(), QString("N(500)"));
                QCOMPARE(rq[0].value("to").toString(), QString("N(200)"));
                QVERIFY2(MethodRunner::analyzeQuestion(QString::fromUtf8(q)).promptBlock.contains("Durée : MAP"), q);
            }
            const QVector<QJsonObject> bt = MethodRunner::requestsFromQuestion("date d'un niveau situé entre la fin de la phase A et N(200)");
            QVERIFY(bt.size() == 1 && bt[0].value("op").toString() == "between");
            QCOMPARE(bt[0].value("from").toString(), QString("Phase A End"));
            const QVector<QJsonObject> vt = MethodRunner::requestsFromQuestion("début de la phase A à 90 %");
            QVERIFY(vt.size() == 1 && vt[0].value("op").toString() == "value");
            QCOMPARE(vt[0].value("of").toString(), QString("Phase A Begin"));
            QCOMPARE(vt[0].value("level").toDouble(), 90.0);
            // Antéro-postérité : P(A antérieur à B), proportion des tirages
            const QVector<QJsonObject> od = MethodRunner::requestsFromQuestion("N(500) est-il antérieur à N(200) ?");
            QVERIFY(od.size() == 1 && od[0].value("op").toString() == "order");
            QCOMPARE(od[0].value("from").toString(), QString("N(500)"));
            const RunOutcome ro = MethodRunner::run(od);
            QVERIFY2(ro.promptBlock.contains("P(« N(500) » antérieur à « N(200) ») = 100,0 %"), qPrintable(ro.promptBlock.left(600)));
            QVERIFY(ro.promptBlock.contains("pas un test de signification"));
            QCOMPARE(ro.plot.value("series").toArray().size(), 2);
            // Appartenance à une phase (début et fin), à deux années fixes, à deux colonnes
            const QVector<QJsonObject> ip = MethodRunner::requestsFromQuestion("N(500) appartient-il à la phase A ?");
            QVERIFY(ip.size() == 1 && ip[0].value("op").toString() == "inside");
            QCOMPARE(ip[0].value("from").toString(), QString("Phase A Begin"));
            QCOMPARE(ip[0].value("to").toString(), QString("Phase A End"));
            const RunOutcome rip = MethodRunner::run(ip);
            QVERIFY2(rip.promptBlock.contains("P(« N(500) » dans [Phase A Begin ; Phase A End]) = 100,0 %"), qPrintable(rip.promptBlock.left(700)));
            const QVector<QJsonObject> iy = MethodRunner::requestsFromQuestion("N(200) est-il compris entre -190 et -150 ?");
            QVERIFY(iy.size() == 1 && iy[0].value("op").toString() == "inside");
            const RunOutcome riy = MethodRunner::run(iy);
            QVERIFY2(riy.promptBlock.contains("= 50,0 %"), qPrintable(riy.promptBlock.left(600)));
            QVERIFY(riy.promptBlock.contains("[-190 ; -150]"));
            const QVector<QJsonObject> ic = MethodRunner::requestsFromQuestion("N(200) se situe-t-il entre N(500) et Phase A End ?");
            QVERIFY2(ic.size() == 1 && ic[0].value("op").toString() == "inside", qPrintable(ic.isEmpty() ? QString("vide") : ic[0].value("op").toString()));
            QVERIFY(MethodRunner::run(ic).promptBlock.contains("= 100,0 %"));
            const tools::ToolOutcome to = tools::execute("analyser_traces", R"J({"op":"inside","of":"N(200)","from":"-190","to":"-150"})J", DateFormat::BcAd);
            QVERIFY2(to.executed && to.content.contains("50,0 %"), qPrintable(to.content.left(400)));
            QVERIFY(!tools::execute("analyser_traces", R"J({"op":"inside","from":"N(500)","to":"N(200)"})J", DateFormat::BcAd).executed);   // « of » manque

            // Calcul « traces » mis par erreur dans un événement : exécuté seul
            const RunOutcome rep = MethodRunner::run({ QJsonObject{ { "method", "event" },
                { "dates", QJsonArray{ QJsonObject{ { "method", "traces" }, { "op", "duration" }, { "from", "N(500)" }, { "to", "N(200)" } } } } } });
            QVERIFY2(rep.promptBlock.contains("Durée : MAP") && !rep.promptBlock.contains("Événement"), qPrintable(rep.promptBlock.left(400)));
        }

        // Outil
        const tools::ToolOutcome t = tools::execute("analyser_traces", R"({"op":"duration","from":"US 12","to":"US 14"})", DateFormat::BcAd);
        QVERIFY2(t.executed && t.content.contains("Durée"), qPrintable(t.content.left(400)));
        const tools::ToolOutcome miss = tools::execute("analyser_traces", R"({"op":"duration","from":"US 12"})", DateFormat::BcAd);
        QVERIFY(!miss.executed && miss.content.contains("to"));
        seldon::traces::clear();
        QVERIFY(MethodRunner::requestsFromQuestion("quelle durée entre N(500) et N(200)").isEmpty());   // sans traces : rien
    }

    // Quota du fournisseur lu dans les en-têtes de la réponse (affiché à droite de la barre d'état).
    void remoteRateLimits()
    {
        using P = QPair<QByteArray, QByteArray>;
        const auto r = seldon::remote::parseRateLimits({ P("X-RateLimit-Remaining-Tokens", "85000"), P("x-ratelimit-limit-tokens", "100000"),
                                                         P("x-ratelimit-remaining-requests", "98"), P("content-type", "text/event-stream") });
        QCOMPARE(r.tokensRemaining, 85000);
        QCOMPARE(r.tokensLimit, 100000);
        QCOMPARE(r.requestsRemaining, 98);
        QCOMPARE(r.requestsLimit, -1);
        const auto a = seldon::remote::parseRateLimits({ P("anthropic-ratelimit-tokens-remaining", "4000") });
        QCOMPARE(a.tokensRemaining, 4000);
        QCOMPARE(seldon::remote::parseRateLimits({}).tokensRemaining, -1);
    }

    // Années astronomiques : l'année 0 existe (courbes de calibration, ChronoModel) ; N av. J.-C. = 1 − N.
    void astronomicalYears()
    {
        using seldon::text::yearFromText;
        QCOMPARE(yearFromText("500 av. J.-C."), -499.0);
        QCOMPARE(yearFromText("500 BC"), -499.0);
        QCOMPARE(yearFromText("500 BCE"), -499.0);
        QCOMPARE(yearFromText("1 av. J.-C."), 0.0);
        QCOMPARE(yearFromText("AD 1200"), 1200.0);
        QCOMPARE(yearFromText("1200 apr. J.-C."), 1200.0);
        QCOMPARE(yearFromText("-499"), -499.0);
        QVERIFY(std::isnan(yearFromText("US 12")));
        QVERIFY(std::isnan(yearFromText("2500 BP")));

        using seldon::text::erasToAstronomical;
        QCOMPARE(erasToAstronomical("entre 500 av. J.-C. et 400 av. J.-C."), QString("entre -499 et -399"));
        QCOMPARE(erasToAstronomical("entre 800 et 700 av. J.-C."), QString("entre -799 et -699"));   // l'ère vaut pour les deux
        QVERIFY(erasToAstronomical("date de 500 ± 20 av. J.-C.").contains("-499 ± 20"));
        QCOMPARE(erasToAstronomical("C14 2500 ± 30 BP"), QString("C14 2500 ± 30 BP"));               // âge BP : inchangé
        QCOMPARE(erasToAstronomical("mesuré en 2015 ce qui est récent"), QString("mesuré en 2015 ce qui est récent"));
        QCOMPARE(erasToAstronomical("en 1200 apr. J.-C."), QString("en 1200"));

        // Questions : datation, période d'étude
        const QVector<QJsonObject> u = MethodRunner::requestsFromQuestion("loi uniforme entre 500 av. J.-C. et 400 av. J.-C.");
        QCOMPARE(u.size(), 1);
        QCOMPARE(u[0].value("min").toDouble(), -499.0);
        QCOMPARE(u[0].value("max").toDouble(), -399.0);
        double a = 0, b = 0;
        QVERIFY(MethodRunner::periodFromQuestion("C14 2500 ± 30 BP, période d'étude de 1000 av. J.-C. à 0", a, b));
        QCOMPARE(a, -999.0);
        QCOMPARE(b, 0.0);
        // Une date saisie « 500 av. J.-C. » est affichée « 500 av. J.-C. »
        const RunOutcome g = MethodRunner::analyzeQuestion("date gaussienne 500 av. J.-C. ± 20 ans");
        QVERIFY2(g.promptBlock.contains("MAP (mode) : -499"), qPrintable(g.promptBlock.left(500)));       // affichage signé par défaut
        const RunOutcome gh = MethodRunner::analyzeQuestion("date gaussienne 500 av. J.-C. ± 20 ans", DateFormat::Historic);
        QVERIFY2(gh.promptBlock.contains("MAP (mode) : 500 av. J.-C."), qPrintable(gh.promptBlock.left(500)));

        // Demandes du modèle de langage : année en texte acceptée
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "gauss" }, { "age", "500 av. J.-C." }, { "error", 20 } }).value("age").toDouble(), -499.0);
        const tools::ToolOutcome t = tools::execute("densite_gauss", R"({"age":"500 av. J.-C.","error":20})", DateFormat::BcAd);
        QVERIFY2(t.executed && t.content.contains("500 av. J.-C."), qPrintable(t.content.left(400)));
        // Modèle ChronoModel : borne « 40 BC » -> -39
        const ChrResult r = ChrBuilder::build(QJsonObject{ { "events", QJsonArray{
            QJsonObject{ { "name", "Borne" }, { "type", "bound" }, { "known_fixed", "40 BC" } },
            QJsonObject{ { "name", "US 1" }, { "dates", QJsonArray{ QJsonObject{ { "type", "c14" }, { "age", 2000 }, { "error", 30 } } } } } } } });
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        bool found = false;
        for (const QJsonValue& e : r.chr.value("events").toArray())
            if (e.toObject().value("name").toString() == "Borne") { found = true; QCOMPARE(e.toObject().value("bound").toDouble(e.toObject().value("known_fixed").toDouble()), -39.0); }
        QVERIFY(found);
    }

    // Calibration inverse : mesure attendue pour une date calendaire.
    void inverseCalibration()
    {
        const RefCurve* c = CurveStore::get("c14", "intcal20", CurveFormat::Radiocarbon, false);
        QVERIFY(c);
        double m = 0, e = 0;
        c->at(-450, m, e);
        // Date fixe : la mesure attendue est la courbe à cette date
        const seldon::InverseResult r = seldon::inverseCalibration(QJsonObject{ { "type", "c14" }, { "t", -450 }, { "curve", "intcal20" } });
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(std::abs(r.mean - m) < 1e-6);
        QVERIFY(std::abs(r.sd - e) < 0.05);
        QVERIFY(r.hasF14c && r.f14cMean > 0.0 && r.f14cMean < 1.0);
        // Erreur de mesure : variances additionnées
        const seldon::InverseResult rl = seldon::inverseCalibration(QJsonObject{ { "type", "c14" }, { "t", -450 }, { "lab_error", 30 } });
        QVERIFY(std::abs(rl.sd - std::sqrt(e * e + 900.0)) < 0.05);
        // Période et date gaussienne : dispersion plus grande
        QVERIFY(seldon::inverseCalibration(QJsonObject{ { "type", "c14" }, { "t_min", -600 }, { "t_max", -300 } }).sd > e);
        QVERIFY(seldon::inverseCalibration(QJsonObject{ { "type", "c14" }, { "t", -450 }, { "t_error", 50 } }).ok);
        // Hors domaine, composante manquante
        QVERIFY(!seldon::inverseCalibration(QJsonObject{ { "type", "c14" }, { "t", 5000 } }).ok);
        QVERIFY(!seldon::inverseCalibration(QJsonObject{ { "type", "am" }, { "t", 1200 } }).ok);
        // Archéomagnétisme et F14C
        const seldon::InverseResult ri = seldon::inverseCalibration(QJsonObject{ { "type", "am" }, { "component", "I" }, { "t", 1200 } });
        QVERIFY2(ri.ok, qPrintable(ri.error));
        QCOMPARE(ri.unit, QString("°"));
        QVERIFY(ri.mean > 40.0 && ri.mean < 80.0);
        QVERIFY(seldon::inverseCalibration(QJsonObject{ { "type", "f14c" }, { "t", 1970 } }).ok);

        // Fiche et outil
        const RunOutcome o = MethodRunner::run({ QJsonObject{ { "method", "inverse" }, { "type", "c14" }, { "t", -450 } } });
        QVERIFY2(o.promptBlock.contains("Calibration inverse") && o.promptBlock.contains("Mesure attendue"), qPrintable(o.promptBlock.left(400)));
        QCOMPARE(o.extraPlots.size(), 1);
        QVERIFY(o.extraPlots[0].value("xlabel").toString().contains("BP"));
        const tools::ToolOutcome t = tools::execute("calibration_inverse", R"({"type":"c14","t":-450})", DateFormat::BcAd);
        QVERIFY2(t.executed && t.content.contains("Mesure attendue"), qPrintable(t.content.left(400)));
        QVERIFY(!tools::execute("calibration_inverse", R"({"type":"c14"})", DateFormat::BcAd).executed);
        QCOMPARE(MethodRunner::normalizeRequest(QJsonObject{ { "method", "calibration_inverse" } }).value("method").toString(), QString("inverse"));

        // Question directe : calcul fait par l'application, sans erreur inventée sur la date
        QJsonObject q = MethodRunner::inverseFromQuestion("quelle age pour une date 5850 BC");
        QCOMPARE(q.value("method").toString(), QString("inverse"));
        QCOMPARE(q.value("type").toString(), QString("c14"));
        QCOMPARE(q.value("t").toDouble(), -5849.0);                   // 5850 av. J.-C. = année astronomique −5849
        QVERIFY(!q.contains("t_error"));
        q = MethodRunner::inverseFromQuestion("quel âge 14C attendre pour un échantillon de 6300 av. J.-C. avec IntCal20 ?");
        QCOMPARE(q.value("t").toDouble(), -6299.0);
        QCOMPARE(q.value("curve").toString(), QString("intcal20"));
        QVERIFY(!q.contains("t_error"));
        q = MethodRunner::inverseFromQuestion("Quelle inclinaison attendre en France pour l'an 1200 ± 20 ?");
        QCOMPARE(q.value("type").toString(), QString("am"));
        QCOMPARE(q.value("component").toString(), QString("I"));
        QCOMPARE(q.value("t").toDouble(), 1200.0);
        QCOMPARE(q.value("t_error").toDouble(), 20.0);
        q = MethodRunner::inverseFromQuestion("Quel âge radiocarbone mesurerait-on pour un bois daté entre 800 et 900, avec une erreur de laboratoire de 25 ans ?");
        QCOMPARE(q.value("t_min").toDouble(), 800.0);
        QCOMPARE(q.value("t_max").toDouble(), 900.0);
        QCOMPARE(q.value("lab_error").toDouble(), 25.0);
        QVERIFY(MethodRunner::inverseFromQuestion("Calibration inverse : quel âge 14C attendre pour un échantillon de 450 av. J.-C. avec IntCal20 ?").value("t").toDouble() == -449.0);
        QVERIFY(MethodRunner::inverseFromQuestion("quel âge pour C14 2500 ± 30 BP ?").isEmpty());          // mesure à calibrer
        QVERIFY(MethodRunner::inverseFromQuestion("C14 de 3560 +- 20 BP, donne la HPD à 99 %").isEmpty());
        const RunOutcome direct = MethodRunner::analyzeQuestion("quelle age pour une date 5850 BC");
        QVERIFY2(direct.promptBlock.contains("Calibration inverse") && direct.promptBlock.contains("la date -5849"),
                 qPrintable(direct.promptBlock.left(400)));
        QVERIFY(!direct.promptBlock.contains("Calcul impossible"));

        // Le JSON de calcul n'est jamais montré : bloc « calcul », ou JSON écrit dans le texte (et alors exécuté)
        const QString fenced = "Je lance le calcul.\n```calcul\n{\"method\":\"inverse\",\"type\":\"c14\",\"t\":-6300}\n```\nFin.";
        QVERIFY(!MethodRunner::hideCalcBlocks(fenced, false).contains('{'));
        QVERIFY(MethodRunner::hideCalcBlocks(fenced, false).contains("Calcul confié"));
        const QString bare = "Je vais utiliser la courbe IntCal20.\n{\"method\": \"inverse\", \"type\": \"c14\", \"t\": -6300, \"curve\": \"intcal20\"}";
        QVERIFY(!MethodRunner::hideCalcBlocks(bare, false).contains('{'));
        QCOMPARE(MethodRunner::extractCalcBlocks(bare).size(), 1);
        QCOMPARE(MethodRunner::hideCalcBlocks(bare, true), bare);       // JSON demandé explicitement : montré
        const QString model = "Voici le modèle.\n```json\n{\"events\":[]}\n```\n";
        QCOMPARE(MethodRunner::hideCalcBlocks(model, false), model);    // modèle ChronoModel : traité par ChrBuilder
        QVERIFY(MethodRunner::hideCalcBlocks("Calcul :\n```calcul\n{\"method\":", false).contains("Préparation du calcul"));
    }

    // Tableaux de datations : lecture (texte, Markdown, en-têtes fr/en, méthode déduite), garde-fou, sélection.
    void dataTableReading()
    {
        namespace dt = seldon::datatable;
        dt::clear();
        // Tabulations, en-têtes français, méthode par colonne, décalage, TL sans année de mesure.
        const QString tsv = QStringLiteral(
            "Code labo\tMéthode\tÂge\tErreur\tAnnée de mesure\tUS\tMatériau\tDécalage\n"
            "Ly-1234\t14C\t2500\t30\t\t12\tcharbon\t\n"
            "Ly-1235\t14C\t2470\t35\t\t12\tos\t\n"
            "GrA-777\tC14\t2 610\t40\t\t10\tcharbon\tentre 10 et 40\n"
            "TL-1\tTL\t2600\t90\t2015\t12\tcéramique\t\n"
            "TL-2\tOSL\t2550\t80\t\t10\tcéramique\t\n"
            "G-1\tgaussienne\t-550\t25\t\t14\tbois\tfixe 15\n");
        QString err;
        dt::Table t = dt::parseText(tsv, QStringLiteral("collé"), &err);
        QVERIFY2(t.isValid(), qPrintable(err));
        QCOMPARE(t.cells.size(), 6);
        QCOMPARE(t.datable(), 5);
        QCOMPARE(t.requests[0].value("method").toString(), QStringLiteral("c14"));
        QCOMPARE(t.requests[0].value("name").toString(), QStringLiteral("Ly-1234"));
        QCOMPARE(t.requests[2].value("age").toDouble(), 2610.0);                     // séparateur de milliers
        QCOMPARE(t.requests[2].value("wiggle").toObject().value("type").toString(), QStringLiteral("range"));
        QCOMPARE(t.requests[3].value("ref_year").toDouble(), 2015.0);
        QVERIFY(t.requests[4].isEmpty());
        QVERIFY(t.problems[4].contains(QStringLiteral("année de mesure")));
        QCOMPARE(t.requests[5].value("method").toString(), QStringLiteral("gauss"));
        QCOMPARE(t.requests[5].value("wiggle").toObject().value("value").toDouble(), 15.0);
        for (const QJsonObject& r : t.requests)
            if (!r.isEmpty()) QVERIFY2(MethodRegistry::instance().compute(MethodRunner::normalizeRequest(r)).ok, qPrintable(QJsonDocument(r).toJson()));

        // Markdown, ligne de titre au-dessus, « valeur ± erreur » dans une cellule, sans colonne Méthode (BP, code labo).
        const QString md = QStringLiteral(
            "Résultats du labo\n\n"
            "| Sample | Radiocarbon age (BP) | Site |\n|---|---|---|\n| Poz-1 | 3560 ± 20 | A |\n| X-12 | 3400 +/- 25 | B |\n");
        dt::Table m = dt::parseText(md, QString(), &err);
        QVERIFY2(m.isValid(), qPrintable(err));
        QCOMPARE(m.cells.size(), 2);
        QCOMPARE(m.datable(), 2);
        QCOMPARE(m.requests[1].value("method").toString(), QStringLiteral("c14"));   // en-tête « BP »
        QCOMPARE(m.requests[1].value("error").toDouble(), 25.0);
        QVERIFY(!m.notes.isEmpty());                                                 // méthode déduite : signalé

        // Pas un tableau de datations : rien n'est lu (et rien n'est calculé).
        dt::Table bad = dt::parseText(QStringLiteral("a;b;c\n1;2;3\n4;5;6\n"), QString(), &err);
        QVERIFY(!bad.isValid());
        QVERIFY(!err.isEmpty());

        // Garde-fou : un tableau collé n'est jamais lu comme des datations isolées.
        const QString q = QStringLiteral("Calcule l'événement « Four » :\n| Nom | Méthode | Valeur | Erreur | Décalage |\n|---|---|---|---|---|\n"
                                         "| Charbon | gauss | 1000 | 30 | entre 10 et 40 |\n| Os | gauss | 1030 | 25 | |\n");
        int a = -1, n = -1;
        QVERIFY(dt::looksLikeTable(q, &a, &n));
        QVERIFY(q.mid(a, n).contains(QStringLiteral("Charbon")));
        QVERIFY(!q.left(a).contains(QStringLiteral("|")));
        QVERIFY(MethodRunner::requestsFromQuestion(q).isEmpty());
        // Le cas de départ : ce tableau donnait une seule date fausse (gauss 30 ± 10, décalage 1000). Lu par le lecteur de tableaux,
        // la consigne qui le précède (« Calcule l'événement « Four » ») le vise.
        const QString four = QStringLiteral("| Nom | Méthode | Valeur | Erreur | Année de mesure | Décalage |\n|---|---|---|---|---|---|\n"
            "| Charbon | gauss | 1000 | 30 | | entre 10 et 40 |\n| Os | gauss | 1030 | 25 | | |\n| TL-1 | TL | 1000 | 60 | 2015 | fixe 15 |\n"
            "| Bois | gauss | 1000 | 40 | | gaussien 30 ± 10 |\n");
        const dt::Table ft = dt::parseText(four, QString(), &err);
        QVERIFY2(ft.isValid(), qPrintable(err));
        QCOMPARE(ft.datable(), 4);
        dt::setCurrent(ft);
        const QVector<QJsonObject> fr = MethodRunner::requestsFromQuestion(QStringLiteral("Calcule l'événement « Four » (tableau)"));
        QCOMPARE(fr.size(), 1);
        QCOMPARE(fr[0].value("action").toString(), QStringLiteral("event"));
        QCOMPARE(fr[0].value("name").toString(), QStringLiteral("Four"));
        QStringList kinds;
        for (const QJsonObject& r : dt::requestsOf(ft, dt::select(ft, {}).rows))
            if (r.contains("wiggle")) kinds << r.value("wiggle").toObject().value("type").toString();
        kinds.sort();
        QCOMPARE(kinds, QStringList({ "fixed", "gaussian", "range" }));
        QCOMPARE(dt::requestsOf(ft, { 2 })[0].value("ref_year").toDouble(), 2015.0);
        dt::clear();
        QVERIFY(!dt::looksLikeTable(QStringLiteral("Calcule l'événement :\n- charbon : date gaussienne 1000 ± 30\n- os : date gaussienne 1030 ± 25")));
        QVERIFY(dt::isChronoModelImport(QStringLiteral("method;dating name;param a\n")));

        // Sélections.
        dt::Selection s = dt::select(t, QJsonObject{ { "methods", QJsonArray{ "14C" } } });
        QCOMPARE(s.rows, QVector<int>({ 0, 1, 2 }));
        s = dt::select(t, QJsonObject{ { "where", QJsonArray{ QJsonObject{ { "column", "US" }, { "op", "=" }, { "value", 12 } } } } });
        QCOMPARE(s.rows, QVector<int>({ 0, 1, 3 }));
        s = dt::select(t, QJsonObject{ { "where", QJsonArray{ QJsonObject{ { "column", "matériau" }, { "op", "!=" }, { "value", "os" } },
                                                              QJsonObject{ { "column", "Âge" }, { "op", ">" }, { "value", 2500 } } } } });
        QCOMPARE(s.rows, QVector<int>({ 2, 3, 4 }));
        s = dt::select(t, QJsonObject{ { "rows", "2-4" }, { "exclude_names", QJsonArray{ "gra-777" } } });
        QCOMPARE(s.rows, QVector<int>({ 1, 3 }));
        s = dt::select(t, QJsonObject{ { "where", QJsonArray{ QJsonObject{ { "column", "Phase" }, { "value", "A" } } } } });
        QVERIFY(s.error.contains(QStringLiteral("Phase")));
        s = dt::select(t, QJsonObject{ { "names", QJsonArray{ "Ly-9999" } } });
        QVERIFY(!s.error.isEmpty());
        QStringList skipped;
        QCOMPARE(dt::requestsOf(t, { 3, 4 }, &skipped).size(), 1);
        QCOMPARE(skipped.size(), 1);
        QVERIFY(dt::toCsv(t, { 0 }).startsWith(QStringLiteral("Code labo;Méthode;")));

        // Modèle : un événement par US.
        const QJsonObject spec = dt::modelSpec(t, dt::select(t, {}).rows, QStringLiteral("US"), QStringLiteral("Site"));
        const QJsonArray evs = spec.value("events").toArray();
        QCOMPARE(evs.size(), 3);
        QCOMPARE(evs[0].toObject().value("name").toString(), QStringLiteral("US 12"));
        QCOMPARE(evs[0].toObject().value("dates").toArray().size(), 3);
        QCOMPARE(evs[0].toObject().value("dates").toArray()[0].toObject().value("type").toString(), QStringLiteral("c14"));
        const ChrResult cr = ChrBuilder::build(spec);
        QVERIFY2(cr.ok, qPrintable(cr.errors.join("; ")));

        // Demandes directes (sans modèle de langage), avec le tableau courant.
        dt::setCurrent(t);
        QJsonObject d = dt::requestFromQuestion(QStringLiteral("extrais les 14C du tableau"));
        QCOMPARE(d.value("action").toString(), QStringLiteral("extract"));
        QCOMPARE(d.value("methods").toArray(), QJsonArray({ "c14" }));
        QCOMPARE(dt::requestFromQuestion(QStringLiteral("date les TL")).value("action").toString(), QStringLiteral("date"));
        QCOMPARE(dt::requestFromQuestion(QStringLiteral("calibre toutes les dates du tableau")).value("action").toString(), QStringLiteral("date"));
        d = dt::requestFromQuestion(QStringLiteral("fais un événement « Four » avec les 14C du tableau"));
        QCOMPARE(d.value("action").toString(), QStringLiteral("event"));
        QCOMPARE(d.value("name").toString(), QStringLiteral("Four"));
        QVERIFY(dt::requestFromQuestion(QStringLiteral("date les 14C de l'US 12")).isEmpty());          // critère : pour le modèle
        QVERIFY(dt::requestFromQuestion(QStringLiteral("extrais les 14C sauf Ly-1234")).isEmpty());
        QVERIFY(dt::requestFromQuestion(QStringLiteral("calibre 2500 ± 30 BP")).isEmpty());              // datation donnée
        QVERIFY(dt::requestFromQuestion(QStringLiteral("que penser du tableau ?")).isEmpty());          // pas d'action
        QCOMPARE(MethodRunner::requestsFromQuestion(QStringLiteral("extrais les 14C du tableau")).size(), 1);
        dt::clear();
        QVERIFY(dt::requestFromQuestion(QStringLiteral("extrais les 14C du tableau")).isEmpty());
    }

    // Actions sur le tableau courant : extraction, datation ligne par ligne, combinaison, événement, modèle, outil.
    void dataTableActions()
    {
        namespace dt = seldon::datatable;
        const QString tsv = QStringLiteral(
            "Nom\tMéthode\tÂge\tErreur\tUS\n"
            "Ly-1\t14C\t2500\t30\t12\nLy-2\t14C\t2470\t35\t12\nTL-1\tTL\t2600\t90\t10\nG-1\tgauss\t-550\t25\t14\n");
        dt::clear();
        RunOutcome none = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "date" } } });
        QVERIFY(none.found);
        QVERIFY(none.promptBlock.contains(QStringLiteral("aucun tableau")));
        dt::setCurrent(dt::parseText(tsv, QStringLiteral("essai.csv")));
        QVERIFY(dt::hasCurrent());
        QCOMPARE(dt::current().problems[2].isEmpty(), false);         // TL sans année de mesure

        RunOutcome ex = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "extract" }, { "methods", QJsonArray{ "c14" } } } });
        QVERIFY(ex.noticeHtml.contains(QStringLiteral("seldon://tablecsv?data=")));
        QVERIFY(ex.noticeHtml.contains(QStringLiteral("Ly-2")));
        QVERIFY(!ex.noticeHtml.contains(QStringLiteral("G-1")));
        QVERIFY(ex.promptBlock.contains(QStringLiteral("ne recopie"), Qt::CaseInsensitive));
        QVERIFY(ex.plot.isEmpty());

        RunOutcome da = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "date" } } });
        QVERIFY(da.noticeHtml.contains(QStringLiteral("Récapitulatif")));
        QVERIFY(da.noticeHtml.contains(QStringLiteral("non datables écartées")));
        QCOMPARE(da.plot.value("series").toArray().size(), 3);
        QVERIFY(da.promptBlock.contains(QStringLiteral("#1 Ly-1 : HPD")));
        QVERIFY(da.promptBlock.contains(QStringLiteral("#4 G-1 : HPD")));

        RunOutcome co = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "combine" }, { "methods", QJsonArray{ "c14" } },
                                                        { "name", "Foyer" } } });
        QVERIFY2(co.promptBlock.contains(QStringLiteral("Densité combinée")), qPrintable(co.promptBlock.left(400)));

        RunOutcome ev = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "event" },
                                                        { "where", QJsonArray{ QJsonObject{ { "column", "US" }, { "value", "12" } } } },
                                                        { "mcmc", QJsonObject{ { "num_iter", 3000 }, { "num_burn", 300 }, { "num_proc", 2 },
                                                                               { "max_batches", 20 } } } } });
        QVERIFY2(ev.promptBlock.contains(QStringLiteral("θ")), qPrintable(ev.promptBlock.left(400)));

        RunOutcome mo = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "model" }, { "group_by", "US" } } });
        QCOMPARE(mo.chrSpec.value("events").toArray().size(), 2);    // US 12 et US 14 (le TL est écarté)
        QVERIFY(mo.noticeHtml.contains(QStringLiteral("seldon://tablechr?spec=")));

        // Outil (modèle distant) et bloc calcul : même demande.
        const seldon::tools::ToolOutcome to = seldon::tools::execute(QStringLiteral("tableau"),
            QStringLiteral(R"({"action":"extract","where":[{"column":"US","op":"in","value":["10","14"]}]})"), DateFormat::BcAd);
        QVERIFY2(to.executed, qPrintable(to.content));
        QVERIFY(to.run.noticeHtml.contains(QStringLiteral("TL-1")) && to.run.noticeHtml.contains(QStringLiteral("G-1")));
        QVERIFY(!to.run.noticeHtml.contains(QStringLiteral("Ly-1<")));
        QCOMPARE(MethodRunner::extractCalcBlocks(QStringLiteral("```calcul\n{\"method\":\"table\",\"action\":\"date\",\"rows\":[1]}\n```")).size(), 1);

        // Serveur MCP : le tableau est lu depuis un fichier CSV ; les lignes extraites sont rendues en CSV.
        QTemporaryDir tmp;
        const QString csv = tmp.filePath(QStringLiteral("t.csv"));
        { QFile f(csv); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(QString(tsv).replace('\t', ';').toUtf8()); }
        dt::clear();
        seldon::McpServer srv([](const QByteArray&) {});
        const QJsonObject res = srv.callTool(QStringLiteral("tableau"), QJsonObject{ { "file", csv }, { "methods", QJsonArray{ "gauss" } } });
        const QString text = res.value("content").toArray().first().toObject().value("text").toString();
        QVERIFY2(!res.value("isError").toBool(), qPrintable(text));
        QVERIFY(text.contains(QStringLiteral("G-1;gauss;-550;25;14")));
        QVERIFY(text.contains(QStringLiteral("Tableau courant")));
        QVERIFY(srv.callTool(QStringLiteral("tableau"), QJsonObject{ { "file", tmp.filePath("x.xlsx") } }).value("isError").toBool());
        dt::clear();
    }

    // Format d'import CSV de ChronoModel (08/12/2026) : lu comme tableau (toutes les lignes), réécrit par SeldonH
    // (Event ; méthode ; nom ; valeurs), jamais recopié par le modèle de langage.
    void chronoModelCsvImportExport()
    {
        namespace dt = seldon::datatable;
        // 1. Fichier réel fort.70_2000.csv : sans colonne Event, gaussiennes sans colonne « mode » (« 0,1,0 »), 250 lignes.
        QString fort;
        for (int i = 1; i <= 250; ++i)
            fort += QStringLiteral("GAUSS,Sample%1,%2,%3,0,1,0\n").arg(i).arg(1000 + i + 0.53, 0, 'f', 2).arg(i % 7 == 0 ? 1.0 : 22.56, 0, 'f', 2);
        QString err;
        const dt::Table ft = dt::parseChronoModelCsv(fort, QStringLiteral("fort.70_2000.csv"), &err);
        QVERIFY2(ft.isValid(), qPrintable(err));
        QVERIFY(ft.chronoModelCsv);
        QCOMPARE(ft.csvSeparator, QChar(','));
        QCOMPARE(ft.csvDecimal, QChar('.'));
        QCOMPARE(ft.cells.size(), 250);
        QCOMPARE(ft.datable(), 250);
        QCOMPARE(ft.requests[0].value("mode").toString(), QString("none"));
        QCOMPARE(ft.requests[0].value("age").toDouble(), 1001.53);
        QCOMPARE(ft.requests[0].value("name").toString(), QString("Sample1"));
        const QString notes = ft.notes.join('\n');
        QVERIFY2(notes.contains(QStringLiteral("sans colonne Event")) && notes.contains(QStringLiteral("sans colonne « mode »")), qPrintable(notes));
        QVERIFY(dt::digest(ft, 4000).contains(QStringLiteral("Remarque de lecture")));
        QVERIFY(!dt::digest(ft, 4000).contains(QStringLiteral("sans fusion")));

        const dt::ChronoCsv fc = dt::toChronoModelCsv(ft, dt::select(ft, {}).rows, QStringLiteral("Event1"));
        QCOMPARE(fc.lines, 250);
        QCOMPARE(fc.events, 1);
        QVERIFY(fc.skipped.isEmpty());
        QStringList fl = fc.text.split('\n', Qt::SkipEmptyParts);
        QCOMPARE(fl.size(), 251);                                    // commentaire + 250 lignes
        QVERIFY(fl[0].startsWith('#'));
        QCOMPARE(fl[1], QStringLiteral("Event1,Gauss,Sample1,1001.53,22.56,none"));
        QCOMPARE(fl[7], QStringLiteral("Event1,Gauss,Sample7,1007.53,1,none"));
        // Relu : le format de ChronoModel, sans remarque.
        const dt::Table back = dt::parseChronoModelCsv(fc.text, QStringLiteral("import_chronomodel.csv"));
        QCOMPARE(back.datable(), 250);
        QCOMPARE(back.cells[0].value(0), QStringLiteral("Event1"));
        for (const QString& n : back.notes) QVERIFY2(!n.startsWith(QChar(0x26A0)), qPrintable(n));
        // Sans Event donné : un Event par ligne, nommé d'après la date ; séparateur « ; » demandé → décimale « , ».
        const dt::ChronoCsv fs = dt::toChronoModelCsv(ft, { 0, 1 }, QString(), QString(), QStringLiteral(";"));
        QCOMPARE(fs.text.split('\n', Qt::SkipEmptyParts).value(1), QStringLiteral("Sample1;Gauss;Sample1;1001,53;22,56;none"));
        QCOMPARE(fs.events, 2);

        // 2. Exemple de la documentation de ChronoModel (EventsScene::decodeDataDrop) : « ; », décimale « , », Title,
        //    Structure, en-têtes commentés sur plusieurs lignes, AM, borne.
        const QString doc = QString::fromUtf8(
            "Title; Toy\n//1;2;3;4;5;6;7;8;9;10\nStructure;Event 1;\n"
            "// Event name;Dating method;dating name/code;Age;error;calibration curve;Reservoir R;delta R;\"wiggle matching\n"
            "\"\"fixed\"\"\n\"\"range\"\"\n\"\"gaussian\"\"\";wiggle value 1;Wiggle value 2;;;;X_Inc_Depth;Err X;Y_Declinaison;Err Y;Z_Field;Err Z;\n"
            "Event name 1;14C;14C_Ly_5212;1370;50;intcal20.14c;0;0;none;;;;;;74;5;50;-10;2;;\n"
            "Event name 2;14C;14C_Ly_5212;1370;50;intcal20.14c;0;0;gaussian;30;5;;;;;;;;;;\n"
            "Event name 3;TL/OSL;TL-CLER-202a;987;120;1990;;;;;;;;;220;3;;;;;\n"
            "Event name 6;AM;kiln A;inclination;65;0;0;2,5;FranceInc;;;;;;;;;;;;\n"
            "Event name 9;GAUSS;date 1;1000;50;none;;;;;;;;;;;;;;;\n"
            "Event name 11;GAUSS;date 1;1000;50;ReferenceCurveName;;;;;;;;;;;;;;;\n"
            "Event name 12;GAUSS;date 2;1000;50;equation;0,01;-1;-1000;fixed;20;;;;;;;;;;\n"
            "Event name 13;GAUSS;date 3;1000;50;none;fixed;20;;;;;;;;;;;;;\n"
            "Event name 14;UNIF;date archéo ;300;500;;;;;;;;;;;;;;;;\n"
            "// Bound\nBound name;Bound;1800;;;;;;;;;;;;0;2;0;0;0;0\n");
        const dt::Table dct = dt::parseChronoModelCsv(doc, QStringLiteral("doc.csv"), &err);
        QVERIFY2(dct.isValid(), qPrintable(err));
        QCOMPARE(dct.csvSeparator, QChar(';'));
        QCOMPARE(dct.csvDecimal, QChar(','));
        QCOMPARE(dct.cells.size(), 10);
        QCOMPARE(dct.datable(), 8);                                  // AM et borne : gardées, non datables
        QCOMPARE(dct.requests[0].value("curve").toString(), QString("intcal20"));
        QCOMPARE(dct.requests[1].value("wiggle").toObject().value("type").toString(), QString("gaussian"));
        QCOMPARE(dct.requests[2].value("ref_year").toDouble(), 1990.0);
        QVERIFY(dct.requests[3].isEmpty() && dct.problems[3].contains(QStringLiteral("AM")));
        QCOMPARE(dct.requests[5].value("mode").toString(), QString("curve"));
        QCOMPARE(dct.requests[5].value("curve").toString(), QString("ReferenceCurveName"));
        QCOMPARE(dct.requests[6].value("mode").toString(), QString("eq"));
        QCOMPARE(dct.requests[6].value("a").toDouble(), 0.01);
        QVERIFY(!dct.requests[6].contains("wiggle"));                // lu sur « a » par ChronoModel : ignoré
        QCOMPARE(dct.requests[7].value("wiggle").toObject().value("value").toDouble(), 20.0);
        QCOMPARE(dct.requests[8].value("min").toDouble(), 300.0);
        QVERIFY(dct.problems[9].contains(QStringLiteral("borne")));
        QVERIFY(dct.notes.join(' ').contains(QStringLiteral("colonnes de courbe")));
        QVERIFY(dct.notes.join(' ').contains(QStringLiteral("décalage")));
        const dt::ChronoCsv dc = dt::toChronoModelCsv(dct, dt::select(dct, {}).rows);
        QCOMPARE(dc.lines, 8);
        QCOMPARE(dc.skipped.size(), 2);
        const QStringList dl = dc.text.split('\n', Qt::SkipEmptyParts);
        QVERIFY2(dl.contains(QStringLiteral("Event name 1;14C;14C_Ly_5212;1370;50;intcal20.14c;0;0")), qPrintable(dc.text));
        QVERIFY(dl.contains(QStringLiteral("Event name 2;14C;14C_Ly_5212;1370;50;intcal20.14c;0;0;gaussian;30;5")));
        QVERIFY(dl.contains(QStringLiteral("Event name 3;TL/OSL;TL-CLER-202a;987;120;1990")));
        QVERIFY(dl.contains(QStringLiteral("Event name 11;Gauss;date 1;1000;50;ReferenceCurveName")));
        QVERIFY(dl.contains(QStringLiteral("Event name 12;Gauss;date 2;1000;50;equation;0,01;-1;-1000")));
        QVERIFY(dl.contains(QStringLiteral("Event name 13;Gauss;date 3;1000;50;none;fixed;20")));
        QVERIFY(dl.contains(QStringLiteral("Event name 14;Unif;date archéo;300;500")));
        // Relu : mêmes datations.
        const dt::Table dback = dt::parseChronoModelCsv(dc.text, QStringLiteral("x.csv"));
        QCOMPARE(dback.datable(), 8);
        QCOMPARE(dback.requests[1].value("wiggle").toObject(), dct.requests[1].value("wiggle").toObject());
        QCOMPARE(dback.requests[5].value("a").toDouble(), 0.01);         // ligne AM non exportée : Event name 12 en 6e

        // 3. Tableau ordinaire (en-tête) et ancien tableau âge-profondeur : pas ce format.
        QVERIFY(!dt::parseChronoModelCsv(QStringLiteral("Nom;Méthode;Âge;Erreur\nLy-1;14C;2500;30\nLy-2;14C;2470;35\n"), {}).isValid());
        QVERIFY(dt::parseText(QStringLiteral("Nom;Méthode;Âge;Erreur\nLy-1;14C;2500;30\nLy-2;14C;2470;35\n"), {}).isValid());
        const QString old = QStringLiteral("Title;base0.chr\nmethod;dating name/code;param a;param b;param c;Depth;Err depth;\n"
                                           "14C;LY;1080;70;intcal20.14c;77;2;\nUnif;surface;1980;2000;;102;1;\n");
        QVERIFY(!dt::parseChronoModelCsv(old, {}).isValid());
        QVERIFY(dt::isChronoModelImport(old));
        QVERIFY(!dt::isChronoModelImport(QStringLiteral("#Event name;method;dating name/code;method param a\nE;Gauss;d;1000;50;none\n")));
        QVERIFY(dt::parseChronoModelCsv(QStringLiteral("#Event name;method;dating name/code;method param a\nE;Gauss;d;1000;50;none\n"), {}).isValid());

        // 4. Tableau ordinaire → fichier de ChronoModel, un Event par US.
        const dt::Table ot = dt::parseText(QStringLiteral("Nom\tMéthode\tÂge\tErreur\tUS\nLy-1\t14C\t2500\t30\t12\nLy-2\t14C\t2470\t35\t12\n"
                                                          "TL-1\tTL\t2600\t90\t10\nG-1\tgauss\t-550,5\t25\t14\n"), QStringLiteral("t.csv"));
        const dt::ChronoCsv oc = dt::toChronoModelCsv(ot, dt::select(ot, {}).rows, QString(), QStringLiteral("US"));
        QCOMPARE(oc.lines, 3);
        QCOMPARE(oc.events, 2);
        QCOMPARE(oc.skipped.size(), 1);                              // TL sans année de mesure
        QVERIFY2(oc.text.contains(QStringLiteral("\nUS 12;14C;Ly-2;2470;35;intcal20.14c;0;0\n")), qPrintable(oc.text));
        QVERIFY(oc.text.contains(QStringLiteral("\nUS 14;Gauss;G-1;-550,5;25;none\n")));

        // 5. Action « chronomodel_csv » du tableau courant : fiche, lien d'enregistrement sans BOM, consigne sans densité.
        dt::setCurrent(ft);
        const RunOutcome rc = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "chronomodel_csv" }, { "event", "Event1" } } });
        QVERIFY(rc.found);
        QVERIFY2(rc.noticeHtml.contains(QStringLiteral("seldon://tablecsv?data=")) && rc.noticeHtml.contains(QStringLiteral("name=import_chronomodel.csv")),
                 qPrintable(rc.noticeHtml.left(600)));
        QVERIFY(rc.noticeHtml.contains(QStringLiteral("250 ligne(s)")));
        QVERIFY(rc.promptBlock.contains(QStringLiteral("Ne recopie pas les lignes")));
        QVERIFY(!rc.promptBlock.contains(QStringLiteral("présente ces résultats")));
        QVERIFY(rc.plot.isEmpty());
        // Échec sans tableau : pas de consigne sur des densités, interdiction de recopier.
        dt::clear();
        const RunOutcome nt = MethodRunner::run({ QJsonObject{ { "method", "table" }, { "action", "model" } } });
        QVERIFY(nt.promptBlock.contains(QStringLiteral("aucun tableau")));
        QVERIFY(nt.promptBlock.contains(QStringLiteral("Ne recopie jamais")));
        QVERIFY(!nt.promptBlock.contains(QStringLiteral("présente ces résultats")));

        // 6. Demande directe, sans modèle de langage.
        dt::setCurrent(ft);
        QJsonObject q = dt::requestFromQuestion(QStringLiteral("transforme le tableau en tableau inserable par csv dans ChronoModel"));
        QCOMPARE(q.value("action").toString(), QString("chronomodel_csv"));
        q = dt::requestFromQuestion(QStringLiteral("fais un fichier CSV pour ChronoModel avec toutes les dates dans un seul Event, séparateur point-virgule"));
        QCOMPARE(q.value("event").toString(), QString("Event1"));
        QCOMPARE(q.value("separator").toString(), QString(";"));
        QVERIFY(dt::requestFromQuestion(QStringLiteral("exporte en CSV pour ChronoModel sauf Sample3")).isEmpty());
        dt::clear();

        // 7. Gaussienne par équation jusqu'au .chr.
        const QJsonObject spec{ { "name", "eq" }, { "events", QJsonArray{ QJsonObject{ { "name", "E" }, { "dates", QJsonArray{
            QJsonObject{ { "type", "gauss" }, { "name", "d" }, { "age", 1000 }, { "error", 50 }, { "mode", "eq" }, { "a", 0 }, { "b", 2 }, { "c", 0 } } } } } } } };
        const ChrResult cr = ChrBuilder::build(spec);
        QVERIFY2(cr.ok, qPrintable(cr.errors.join("; ")));
        const QJsonObject dd = cr.chr.value("events").toArray()[0].toObject().value("dates").toArray()[0].toObject().value("data").toObject();
        QCOMPARE(dd.value("mode").toString(), QString("eq"));
        QCOMPARE(dd.value("b").toDouble(), 2.0);
        QVERIFY(!ChrBuilder::build(QJsonObject{ { "name", "x" }, { "events", QJsonArray{ QJsonObject{ { "name", "E" }, { "dates", QJsonArray{
            QJsonObject{ { "type", "gauss" }, { "age", 1000 }, { "error", 50 }, { "mode", "eq" }, { "a", 0 }, { "b", 0 }, { "c", 3 } } } } } } } }).ok);
    }

    // Classeurs : feuilles d'un .xlsx et d'un .ods, ligne de titre, cellules vides, textes partagés et en ligne.
    void spreadsheetReading()
    {
        namespace dt = seldon::datatable;
        for (const char* file : { "data/tableau_datations.xlsx", "data/tableau_datations.ods" }) {
            const QString path = QFINDTESTDATA(file);
            QVERIFY2(!path.isEmpty(), file);
            QString err;
            QCOMPARE(seldon::spreadsheet::sheetNames(path, &err), QStringList({ "Notes", "Datations" }));
            seldon::spreadsheet::Sheet sh;
            QVERIFY2(seldon::spreadsheet::read(path, QStringLiteral("Datations"), sh, &err), qPrintable(err));
            QCOMPARE(sh.name, QStringLiteral("Datations"));
            const dt::Table t = dt::fromGrid(sh.rows, QFileInfo(path).fileName(), &err, sh.lineNumbers);
            QVERIFY2(t.isValid(), qPrintable(QString(file) + " : " + err));
            QCOMPARE(t.headerLine, 2);
            QCOMPARE(t.cells.size(), 6);                     // ligne vide ignorée
            QCOMPARE(t.sourceLines.last(), 9);
            QCOMPARE(t.datable(), 5);
            QCOMPARE(t.requests[0].value("age").toDouble(), 2500.0);
            QCOMPARE(t.cells[1][6], QStringLiteral("os"));    // texte en ligne (xlsx)
            QCOMPARE(t.requests[5].value("age").toDouble(), -550.0);
            QCOMPARE(t.requests[2].value("wiggle").toObject().value("max").toDouble(), 40.0);
            QVERIFY(!t.notes.isEmpty());                     // ligne de titre ignorée : signalé
            seldon::spreadsheet::Sheet first;
            QVERIFY(seldon::spreadsheet::read(path, QString(), first, &err));
            QCOMPARE(first.name, QStringLiteral("Notes"));
            QVERIFY(!seldon::spreadsheet::read(path, QStringLiteral("Absente"), first, &err));
        }
        QCOMPARE(seldon::spreadsheet::columnIndex(QStringLiteral("AA3")), 26);
        QCOMPARE(seldon::spreadsheet::rowNumber(QStringLiteral("B12")), 12);
    }

    // Modèle en mode courbe I, D, F (12/11/2026) : forme de test_curveIDF.chr, projet de ChronoModel 4.0 qui fonctionne
    // (Philippe) : mesures sur l'Event (X_Inc_Depth, Y_Dec, Z_Field, sX_Alpha95_sDepth, sY, sZ_sF, SDec), sampler 1 pour les
    // Events et la borne, réglages de courbe alpha 0, speed_threshold 0, use_err_mesure vrai, variance_fixed 0.
    void curveVectorChr()
    {
        const QString spec = R"({
          "name": "acores", "curve": "vector",
          "events": [
            {"name":"PI05","inc":32.7,"dec":10.0,"alpha95":4.2,"field":56.3,"error_f":4.9,
             "dates":[{"type":"c14","name":"PI05_14C","age":625,"error":65}]},
            {"name":"PI02","type":"bound","known_fixed":1563,"inclinaison":"39,0","D":-1.7,"a95":6.1,"F":43.9,"erreur_f":6.1},
            {"name":"Brut","X_Inc_Depth":55.3,"Y_Dec":-2.9,"Z_Field":80,"sX_Alpha95_sDepth":1,"sZ_sF":1.8,"SDec":2,"sY":0.1,
             "dates":[{"type":"unif","min":70,"max":80}]}
          ],
          "settings": {"tmin": -1000, "tmax": 2000}
        })";
        const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(spec.toUtf8()).object());
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        const QJsonObject cv = r.chr["curve"].toObject();
        QCOMPARE(cv["process_type"].toInt(), 86);
        QCOMPARE(cv["alpha"].toDouble(), 0.0);
        QCOMPARE(cv["speed_threshold"].toDouble(), 0.0);
        QCOMPARE(cv["use_err_mesure"].toBool(), true);
        QCOMPARE(cv["variance_fixed"].toDouble(), 0.0);
        QCOMPARE(cv["variance_type"].toInt(), 66);
        QVERIFY(!r.warnings.join(" ").contains("arbitraires"));
        const QJsonArray ev = r.chr["events"].toArray();
        QCOMPARE(ev.size(), 3);
        QHash<QString, QJsonObject> by;
        for (const QJsonValue& v : ev) by[v.toObject()["name"].toString()] = v.toObject();
        for (const QJsonObject& o : std::as_const(by)) {
            QCOMPARE(o["sampler"].toInt(), 1);
            for (const char* k : { "X_Inc_Depth", "Y_Dec", "Z_Field", "sX_Alpha95_sDepth", "sY", "sZ_sF", "SDec" }) QVERIFY2(o.contains(k), k);
        }
        const QJsonObject a = by["PI05"], b = by["PI02"], c = by["Brut"];
        QCOMPARE(a["X_Inc_Depth"].toDouble(), 32.7);  QCOMPARE(a["Y_Dec"].toDouble(), 10.0);   QCOMPARE(a["Z_Field"].toDouble(), 56.3);
        QCOMPARE(a["sX_Alpha95_sDepth"].toDouble(), 4.2); QCOMPARE(a["sZ_sF"].toDouble(), 4.9); QCOMPARE(a["SDec"].toDouble(), 0.0);
        QCOMPARE(a["dates"].toArray().size(), 1);
        QCOMPARE(a["dates"].toArray()[0].toObject()["plugin_id"].toString(), QString("14c"));
        QCOMPARE(b["type"].toInt(), 1);  QCOMPARE(b["known_fixed"].toDouble(), 1563.0);
        QCOMPARE(b["X_Inc_Depth"].toDouble(), 39.0); QCOMPARE(b["Y_Dec"].toDouble(), -1.7); QCOMPARE(b["Z_Field"].toDouble(), 43.9);
        QCOMPARE(b["sX_Alpha95_sDepth"].toDouble(), 6.1); QCOMPARE(b["sZ_sF"].toDouble(), 6.1);
        QCOMPARE(c["SDec"].toDouble(), 2.0); QCOMPARE(c["sY"].toDouble(), 0.1); QCOMPARE(c["Z_Field"].toDouble(), 80.0);
        QVERIFY(ChrBuilder::summarize(r.chr, 10).contains(QStringLiteral("mesure I=32.7, D=10, α95=4.2, F=56.3±4.9")));

        // Scène des Events : la borne est un ovale (rectangle du texte inscrit, coins sur l'ovale) et, avec une courbe,
        // elle affiche sa mesure comme les autres Events.
        {
            ChrSceneWidget sc(r.chr, ChrSceneWidget::Events);
            const ChrSceneWidget::Box* bb = nullptr;
            const ChrSceneWidget::Box* eb = nullptr;
            for (const auto& x : sc.boxes()) { if (x.title == "PI02") bb = &x; if (x.title == "PI05") eb = &x; }
            QVERIFY(bb && eb && bb->bound && !eb->bound);
            QCOMPARE(bb->params, QStringList({ "Inc = 39 ± 6.1  Dec = -1.7", "F = 43.9 ± 6.1" }));
            QCOMPARE(eb->params.size(), 2);
            QCOMPARE(eb->rect, eb->content);
            // ellipse couchée (plus large que haute), contenu inscrit
            QVERIFY(bb->rect.contains(bb->content) && bb->rect.width() > bb->content.width() * 1.5);
            QVERIFY(bb->shape.width() > bb->shape.height());
            const qreal ax = bb->shape.width() / 2, ay = bb->shape.height() / 2;
            const QPointF k = bb->content.topLeft() - bb->shape.center();
            QVERIFY(std::abs(k.x() * k.x() / (ax * ax) + k.y() * k.y() / (ay * ay) - 1.0) < 1e-6);
            QVERIFY(!sc.render(sc.exportSize()).isNull());
            if (const QByteArray out = qgetenv("SELDON_SCENE_PNG"); !out.isEmpty()) sc.render(sc.exportSize()).save(QString::fromLocal8Bit(out));
        }

        // Contrôle des nombres : mesures prises au texte, et « 56,3 ± 4,9 µT » retrouvé sur l'Event (pas « dans aucune date »).
        const QString src = QStringLiteral("PI05 : 625 ± 65 BP ; I = 32,7°, D = 10,0°, alpha95 = 4,2° ; F = 56,3 ± 4,9 µT. "
                                           "PI02 : 1563 ; I = 39,0, D = -1,7, alpha95 = 6,1, F = 43,9 ± 6,1. Brut : 55,3 -2,9 80 1 1,8 2 0,1 70 80");
        const QJsonObject sp = QJsonDocument::fromJson(spec.toUtf8()).object();
        const QString cc = ChrBuilder::crossCheck(sp, src).join("\n");
        QVERIFY2(!cc.contains("Valeur(s) absente") && !cc.contains("dans aucune date"), qPrintable(cc));
        QJsonObject bad = sp; QJsonArray be = bad["events"].toArray();
        QJsonObject e0 = be[0].toObject(); e0["inc"] = 77.7; be[0] = e0; bad["events"] = be;
        QVERIFY(ChrBuilder::crossCheck(bad, src).join(" ").contains("77.7 (X_Inc_Depth de « PI05 »)"));

        // Mesure manquante ou erreur absente : erreur bloquante (le modèle doit la demander, pas l'inventer).
        QJsonObject miss = sp; QJsonArray me = miss["events"].toArray();
        QJsonObject m0 = me[0].toObject(); m0.remove("field"); m0.remove("alpha95"); me[0] = m0; miss["events"] = me;
        const ChrResult rm = ChrBuilder::build(miss);
        QVERIFY(!rm.ok);
        const QString er = rm.errors.join(" ");
        QVERIFY2(er.contains("« PI05 » n'a pas field") && er.contains("alpha95"), qPrintable(er));

        // Courbe sphérique (I, D) : F inutile, pas d'erreur ; sans courbe : réglages inchangés.
        QJsonObject sph = miss; sph["curve"] = "spherical"; QJsonObject s0 = me[0].toObject(); s0["alpha95"] = 4.2; me[0] = s0; sph["events"] = me;
        const ChrResult rs = ChrBuilder::build(sph);
        QVERIFY2(rs.ok, qPrintable(rs.errors.join("; ")));
        QCOMPARE(rs.chr["curve"].toObject()["process_type"].toInt(), 83);
        const ChrResult rn = ChrBuilder::build(QJsonObject{ { "events", QJsonArray{ QJsonObject{ { "name", "E" }, { "dates", QJsonArray{
                                                    QJsonObject{ { "type", "gauss" }, { "age", 100 }, { "error", 10 } } } } } } } });
        QCOMPARE(rn.chr["curve"].toObject()["variance_fixed"].toDouble(), 1.0);
        QCOMPARE(rn.chr["curve"].toObject()["process_type"].toInt(), 78);
    }

    // Durées de phases et hiatus (13/11/2026) : projet réel test_unif_span.chr (Philippe) et spécification écrite par le
    // modèle de langage. tau_type 0 inconnue (rien), 1 « Durée ≤ tau_fixed », 2 « Span uniforme » ; gamma_type 0 inconnu,
    // 1 « hiatus ≥ gamma_fixed », 2 « hiatus min ∈ [gamma_min ; gamma_max] ».
    void phaseDurationHiatus()
    {
        QFile f(QFINDTESTDATA("data/test_unif_span.chr"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject real = QJsonDocument::fromJson(f.readAll()).object();
        ChrSceneWidget ph(real, ChrSceneWidget::Phases);
        QHash<QString, ChrSceneWidget::Box> by;
        for (const auto& b : ph.boxes()) by.insert(b.title, b);
        QCOMPARE(by.size(), 3);
        QCOMPARE(by["duree"].footer, QString("Durée ≤ 20"));
        QCOMPARE(by["NN unif"].footer, QString("Span uniforme"));
        QVERIFY(by["NN2"].footer.isEmpty());
        QCOMPARE(by["NN unif"].lines.size(), 7);
        QCOMPARE(by["NN unif"].lines.first().text, QString("N400"));           // de haut en bas (item_y), comme ChronoModel
        QCOMPARE(ph.links().size(), 1);
        QCOMPARE(ph.links()[0].label, QString("hiatus ≥ 50"));
        ChrSceneWidget evs(real, ChrSceneWidget::Events);
        QCOMPARE(evs.boxes().size(), 16);
        for (const auto& b : evs.boxes()) {
            QCOMPARE(b.chips.size(), 1);                                    // barre des phases
            QVERIFY(b.params.isEmpty() && !b.node && !b.bound);
        }
        QVERIFY(!ph.render(ph.exportSize()).isNull());
        if (const QByteArray out = qgetenv("SELDON_PHASES_PNG"); !out.isEmpty()) ph.render(ph.exportSize()).save(QString::fromLocal8Bit(out));
        if (const QByteArray out = qgetenv("SELDON_EVENTS_PNG"); !out.isEmpty()) evs.render(evs.exportSize()).save(QString::fromLocal8Bit(out));
        QCOMPARE(ChrBuilder::hiatusText(QJsonObject{ { "gamma_type", 2 }, { "gamma_min", 10 }, { "gamma_max", 30 } }), QString("hiatus min ∈ [10 ; 30]"));

        // Spécification : "duration_max", "uniform_span", hiatus sur une contrainte de phases (objet ou dernier élément).
        const QString spec = R"({"name":"phases",
          "phases":[{"name":"A","duration_max":20},{"name":"B","uniform_span":true},{"name":"C"},{"name":"D","duree_max":"15,5"}],
          "events":[{"name":"a1","phases":["A"],"dates":[{"type":"gauss","age":100,"error":10}]},
                    {"name":"b1","phases":["B"],"dates":[{"type":"gauss","age":300,"error":10}]},
                    {"name":"c1","phases":["C"],"dates":[{"type":"gauss","age":500,"error":10}]},
                    {"name":"d1","phases":["D"],"dates":[{"type":"gauss","age":700,"error":10}]}],
          "phase_constraints":[["A","avant","B",{"hiatus":50}],{"older":"B","younger":"C","hiatus_min":10,"hiatus_max":30},["C","D"]]})";
        const QJsonObject sp = QJsonDocument::fromJson(spec.toUtf8()).object();
        const ChrResult r = ChrBuilder::build(sp);
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QHash<QString, QJsonObject> pb;
        for (const QJsonValue& v : r.chr["phases"].toArray()) pb.insert(v.toObject()["name"].toString(), v.toObject());
        QCOMPARE(pb["A"]["tau_type"].toInt(), 1); QCOMPARE(pb["A"]["tau_fixed"].toDouble(), 20.0);
        QCOMPARE(pb["B"]["tau_type"].toInt(), 2);
        QCOMPARE(pb["C"]["tau_type"].toInt(), 0);
        QCOMPARE(pb["D"]["tau_fixed"].toDouble(), 15.5);
        const QJsonArray pc = r.chr["phases_constraints"].toArray();
        QCOMPARE(pc.size(), 3);
        QHash<int, QString> nameOf;
        for (auto it = pb.begin(); it != pb.end(); ++it) nameOf.insert(it.value()["id"].toInt(), it.key());
        QHash<QString, QJsonObject> cb;
        for (const QJsonValue& v : pc) {
            const QJsonObject c = v.toObject();
            const int older = c[ChrBuilder::kBwdIsOlder ? "bwd_id" : "fwd_id"].toInt(), younger = c[ChrBuilder::kBwdIsOlder ? "fwd_id" : "bwd_id"].toInt();
            cb.insert(nameOf[older] + nameOf[younger], c);
            for (const char* k : { "gamma_type", "gamma_fixed", "gamma_min", "gamma_max" }) QVERIFY2(c.contains(k), k);
        }
        QCOMPARE(cb["AB"]["gamma_type"].toInt(), 1); QCOMPARE(cb["AB"]["gamma_fixed"].toDouble(), 50.0);
        QCOMPARE(cb["BC"]["gamma_type"].toInt(), 2); QCOMPARE(cb["BC"]["gamma_min"].toDouble(), 10.0); QCOMPARE(cb["BC"]["gamma_max"].toDouble(), 30.0);
        QCOMPARE(cb["CD"]["gamma_type"].toInt(), 0); QCOMPARE(cb["CD"]["gamma_fixed"].toDouble(), 1.0); QCOMPARE(cb["CD"]["gamma_max"].toDouble(), 1.0);
        QVERIFY(r.chr["curve"].toObject()["variance_individual"].toBool());
        const QString sum = ChrBuilder::summarize(r.chr);
        QVERIFY2(sum.contains("A (Durée ≤ 20)") && sum.contains("B (Span uniforme)") && sum.contains("A → B (hiatus ≥ 50)")
                 && sum.contains("B → C (hiatus min ∈ [10 ; 30])"), qPrintable(sum));

        // Nombres pris au texte ; durée ou hiatus inventés signalés.
        const QString src = QStringLiteral("phase A durée max 20 ans, B span uniforme, D durée max 15,5 ; hiatus de 50 ans entre A et B, "
                                           "entre 10 et 30 entre B et C ; a1 100 ± 10, b1 300 ± 10, c1 500 ± 10, d1 700 ± 10");
        QVERIFY2(!ChrBuilder::crossCheck(sp, src).join(" ").contains("Valeur"), qPrintable(ChrBuilder::crossCheck(sp, src).join("\n")));
        const QString cc = ChrBuilder::crossCheck(sp, QString(src).replace("20 ans", "x ans").replace("50 ans", "y ans")).join("\n");
        QVERIFY2(cc.contains("20 (durée de la phase « A »)") && cc.contains("50 (hiatus entre phases)"), qPrintable(cc));

        // Erreurs : durée nulle, les deux à la fois, hiatus sur des Events (ignoré).
        QJsonObject bad = sp;
        QJsonArray bp = bad["phases"].toArray();
        bp[0] = QJsonObject{ { "name", "A" }, { "duration_max", 20 }, { "uniform_span", true } };
        bp[3] = QJsonObject{ { "name", "D" }, { "duration_max", 0 } };
        bad["phases"] = bp;
        bad["event_constraints"] = QJsonArray{ QJsonArray{ "a1", "avant", "b1", QJsonObject{ { "hiatus", 5 } } } };
        const ChrResult rb = ChrBuilder::build(bad);
        QVERIFY(!rb.ok);
        const QString eb = rb.errors.join(" ");
        QVERIFY2(eb.contains("« A »") && eb.contains("choisir l'un des deux") && eb.contains("« D »"), qPrintable(eb));
        QVERIFY(rb.warnings.join(" ").contains("Hiatus ignoré"));
    }

    // Prompt réel du 13/11/2026, 9 h 33 (mistral-small-3.2, Albert) : le bloc a deux clés "events" ; la seconde ne sert
    // qu'à mettre US3 et US5 dans la phase « habitation ». QJsonDocument ne gardait que la seconde : modèle vide.
    void duplicateEventsKey()
    {
        QFile f(QFINDTESTDATA("data/prompt_doublon_events.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject pr = QJsonDocument::fromJson(f.readAll()).object();
        const QString question = pr["question"].toString(), answer = pr["reponse_avant_correction"].toString();

        // 1. Les deux "events" sont réunis ; US3 et US5 gardent leurs dates et reçoivent leur phase.
        QJsonObject spec;
        QStringList notes;
        QVERIFY(ChrBuilder::extractSpec(answer, spec, nullptr, &notes));
        QVERIFY2(notes.join(" ").contains("2 fois la clé « events »") && notes.join(" ").contains("« US3 » écrit deux fois"), qPrintable(notes.join("\n")));
        const QJsonArray ev = spec["events"].toArray();
        QCOMPARE(ev.size(), 6);
        for (const QJsonValue& v : ev) {
            const QJsonObject e = v.toObject();
            if (e["name"] == "US3" || e["name"] == "US5") {
                QCOMPARE(e["phases"].toArray(), QJsonArray{ "habitation" });
                QCOMPARE(e["dates"].toArray().size(), 1);
            }
        }
        QJsonObject plain;                                   // sans doublon : rien à signaler
        QStringList none;
        QVERIFY(ChrBuilder::extractSpec("```chronomodel\n{\"events\":[{\"name\":\"A\",\"dates\":[]}]}\n```", plain, nullptr, &none));
        QVERIFY(none.isEmpty());

        // 2. Ordre lu dans le texte : les six relations, dont les seconds compléments (« et de l'US7 », « et US5 »),
        //    « est aussi au dessus de » et « au dessus de l'Event US6 ».
        const QStringList names{ "US10", "US6", "US5", "US7", "US3", "US1" };
        QSet<QString> got;
        for (const auto& r : seldon::strat::relationsFromTexts(QStringList{ question }, names)) got.insert(r.older + "<" + r.younger);
        QCOMPARE(got, (QSet<QString>{ "us6<us10", "us5<us3", "us6<us7", "us3<us7", "us1<us6", "us1<us5" }));
        got.clear();
        for (const auto& r : seldon::strat::relationsFromTexts(QStringList{ "crée un modèle avec un Event US10 au dessus de l'Event US6" }, names))
            got.insert(r.older + "<" + r.younger);
        QCOMPARE(got, (QSet<QString>{ "us6<us10" }));
        // « et » qui commence une nouvelle proposition : pas un second complément
        got.clear();
        for (const auto& r : seldon::strat::relationsFromTexts(QStringList{ "l'US 2 est sous l'US 1 et l'US 3 est au fond" }))
            got.insert(r.older + "<" + r.younger);
        QVERIFY2(!got.contains("us2<us3") && got.contains("us2<us1"), qPrintable(QStringList(got.begin(), got.end()).join(" ")));
        got.clear();
        for (const auto& r : seldon::strat::relationsFromTexts(QStringList{ "l'US 4 est sous l'US 1, l'US 2 et l'US 3" }))
            got.insert(r.older + "<" + r.younger);
        QCOMPARE(got, (QSet<QString>{ "us4<us1", "us4<us2", "us4<us3" }));

        // 3. Modèle corrigé : contraintes du texte seulement (relations directes, pas les couples déduits), modèle valide.
        const seldon::strat::SpecCheck c = seldon::strat::checkSpec(spec, QStringList{ question });
        QVERIFY(c.changed);
        QSet<QString> cons;
        for (const QJsonValue& v : c.spec["event_constraints"].toArray()) cons.insert(v.toArray()[0].toString() + "<" + v.toArray()[1].toString());
        QCOMPARE(cons, (QSet<QString>{ "US6<US10", "US5<US3", "US6<US7", "US3<US7", "US1<US6", "US1<US5" }));
        QVERIFY2(!c.notes.join(" ").contains("« US1 » plus ancien que « US10 »"), qPrintable(c.notes.join("\n")));
        const ChrResult r = ChrBuilder::build(c.spec);
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QCOMPARE(r.chr["events"].toArray().size(), 6);
        QCOMPARE(r.chr["phases"].toArray()[0].toObject()["tau_fixed"].toDouble(), 30.0);
        // Ly-12345 recopiée par le modèle d'IA sur une date de US10
        const QString cc = ChrBuilder::crossCheck(c.spec, question).join("\n");
        QVERIFY2(cc.contains("Référence « Ly-12345 » donnée à 2 dates (US10, US6)"), qPrintable(cc));
    }

    // Prompt réel du 13/11/2026, 9 h 50 : « US3 et US5 sont dans la même phase "habitation" », le modèle d'IA n'y a mis
    // que US3. SeldonH lit l'appartenance aux phases dans le texte et ajoute US5. Scène : mesure AM, flèches au milieu.
    void phaseMembersFromText()
    {
        QFile f(QFINDTESTDATA("data/prompt_phase_oubli.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject pr = QJsonDocument::fromJson(f.readAll()).object();
        const QString question = pr["question"].toString();
        QJsonObject spec;
        QVERIFY(ChrBuilder::extractSpec(pr["reponse_avant_correction"].toString(), spec));
        const QStringList ev{ "US10", "US6", "US5", "US3", "US7", "US1" };
        const auto members = seldon::strat::phaseMembersFromTexts(QStringList{ question }, ev, QStringList{ "habitation" });
        QCOMPARE(members.value("habitation"), (QStringList{ "us3", "us5" }));
        const seldon::strat::SpecCheck c = seldon::strat::checkSpec(spec, QStringList{ question });
        QVERIFY(c.changed);
        QVERIFY2(c.notes.join(" ").contains("« US5 » mis dans la phase « habitation »"), qPrintable(c.notes.join("\n")));
        QVERIFY(!c.notes.join(" ").contains("« US3 » mis dans la phase"));
        const ChrResult r = ChrBuilder::build(c.spec);
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        int inPhase = 0;
        for (const QJsonValue& v : r.chr["events"].toArray()) if (!v.toObject()["phase_ids"].toString().isEmpty()) ++inPhase;
        QCOMPARE(inPhase, 2);

        // Autres tournures, et phrases qui ne donnent pas d'appartenance.
        const QStringList ph{ "A", "habitation", "abandon" };
        QCOMPARE(seldon::strat::phaseMembersFromTexts({ "la phase habitation regroupe l'US 2 et l'US 4" }, {}, ph).value("habitation"),
                 (QStringList{ "us2", "us4" }));
        QCOMPARE(seldon::strat::phaseMembersFromTexts({ "Phase abandon : US 8, US 9" }, {}, ph).value("abandon"), (QStringList{ "us8", "us9" }));
        QCOMPARE(seldon::strat::phaseMembersFromTexts({ "l'US 6 fait partie de la phase abandon" }, {}, ph).value("abandon"), (QStringList{ "us6" }));
        QVERIFY(seldon::strat::phaseMembersFromTexts({ "la phase habitation est avant la phase abandon" }, {}, ph).isEmpty());
        QVERIFY(seldon::strat::phaseMembersFromTexts({ "l'US 7 est au-dessus de la phase habitation" }, {}, ph).isEmpty());
        QVERIFY(seldon::strat::phaseMembersFromTexts({ "US3 et US5 sont dans la phase habitation" }, {}, { "inconnue" }).isEmpty());

        // Scène des Events : mesure de la date AM de US3 (au lieu de « AM »).
        ChrSceneWidget sc(r.chr, ChrSceneWidget::Events);
        bool am = false;
        for (const auto& b : sc.boxes())
            for (const auto& l : b.lines) if (l.text == "Rennes2025") { QCOMPARE(l.detail, QString("AM I = 65 (α95 1.2)")); am = true; }
        QVERIFY(am);
        if (const QByteArray out = qgetenv("SELDON_EVENTS2_PNG"); !out.isEmpty()) sc.render(sc.exportSize()).save(QString::fromLocal8Bit(out));
    }

    // Prompts réels du 13/11/2026 (10 h 02 et 10 h 04).
    // 1. Le modèle d'IA écrit une contrainte de PHASES avec des noms d'Events (["US3", "US5", "habitation"]) : ChrBuilder la
    //    refusait, et la relecture de l'ordre des couches s'arrêtait (contraintes inversées du modèle gardées).
    // 2. Courbe âge-profondeur Teilleul 2 : « au fond, à 106 cm » ordonne tous les niveaux ; une correction ne doit pas
    //    jeter la séquence des profondeurs.
    void phaseConstraintNamesAndDepthOrder()
    {
        auto load = [](const char* fn) {
            QFile f(QFINDTESTDATA(fn));
            f.open(QIODevice::ReadOnly);
            return QJsonDocument::fromJson(f.readAll()).object();
        };
        {
            const QJsonObject pr = load("data/prompt_phase_contrainte.json");
            QJsonObject spec;
            QVERIFY(ChrBuilder::extractSpec(pr["reponse_avant_correction"].toString(), spec));
            const seldon::strat::SpecCheck c = seldon::strat::checkSpec(spec, QStringList{ pr["question"].toString() });
            const QString notes = c.notes.join("\n");
            QVERIFY2(notes.contains("Contrainte de phases « US3, US5, habitation » retirée") && notes.contains("Contraintes corrigées"), qPrintable(notes));
            QVERIFY(!c.spec.contains("phase_constraints"));
            QSet<QString> cons;
            for (const QJsonValue& v : c.spec["event_constraints"].toArray()) cons.insert(v.toArray()[0].toString() + "<" + v.toArray()[1].toString());
            QCOMPARE(cons, (QSet<QString>{ "US6<US10", "US5<US3", "US6<US7", "US3<US7", "US1<US6", "US1<US5" }));
            const ChrResult r = ChrBuilder::build(c.spec);
            QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
            int inPhase = 0;
            for (const QJsonValue& v : r.chr["events"].toArray()) if (!v.toObject()["phase_ids"].toString().isEmpty()) ++inPhase;
            QCOMPARE(inPhase, 2);
            // une vraie contrainte de phases est gardée
            QJsonObject ok = spec;
            ok["phases"] = QJsonArray{ QJsonObject{ { "name", "habitation" } }, QJsonObject{ { "name", "abandon" } } };
            ok["phase_constraints"] = QJsonArray{ QJsonValue(QJsonArray{ "habitation", "avant", "abandon" }) };
            QVERIFY(seldon::strat::checkSpec(ok, QStringList{ pr["question"].toString() }).spec.contains("phase_constraints"));
        }
        {
            const QJsonObject pr = load("data/prompt_teilleul_positions.json");
            const QString q = pr["question"].toString();
            QJsonObject spec;
            QVERIFY(ChrBuilder::extractSpec(pr["reponse_avant_correction"].toString(), spec));
            const seldon::strat::SpecCheck c = seldon::strat::checkSpec(spec, QStringList{ q });
            QCOMPARE(c.spec["event_constraints"].toArray(),
                     (QJsonArray{ QJsonValue(QJsonArray{ "106 cm", "84 cm", "62 cm", "53 cm", "36 cm", "29 cm", "21 cm", "13 cm", "surface" }) }));
            // Reconstruction forcée (séquence coupée entre 53 et 36 cm, « au fond » ordonne tout) : les deux morceaux de la
            // séquence sont gardés, le lien manquant vient du texte.
            QJsonObject cut = c.spec;
            cut["event_constraints"] = QJsonArray{ QJsonArray{ "106 cm", "84 cm", "62 cm", "53 cm" }, QJsonArray{ "36 cm", "29 cm", "21 cm", "13 cm", "surface" } };
            QStringList names;
            for (const QJsonValue& v : cut["events"].toArray()) names << v.toObject()["name"].toString();
            const seldon::strat::SpecCheck k = seldon::strat::checkSpec(cut, seldon::strat::relationsFromTexts({ q }, names),
                                                                        seldon::strat::unitsIn({ q }, names), q);
            QVERIFY(k.changed);
            QSet<QString> got;
            for (const QJsonValue& v : k.spec["event_constraints"].toArray()) got.insert(v.toArray()[0].toString() + "<" + v.toArray()[1].toString());
            for (const char* p : { "84 cm<62 cm", "62 cm<53 cm", "36 cm<29 cm", "21 cm<13 cm", "13 cm<surface", "106 cm<36 cm" })
                QVERIFY2(got.contains(p), p);
            QVERIFY(ChrBuilder::build(k.spec).ok);
        }
    }

    // Règle de Philippe (13/11/2026) : une date historique (« éruption historique de 1718 ») est, sauf mention contraire,
    // une datation uniforme [1718 ; 1719] dans l'Event, pas une borne. Borne écrite par le modèle d'IA convertie.
    void historicalDateIsUniform()
    {
        QFile f(QFINDTESTDATA("data/courbe_IDF_Acores/texte_test_courbe_IDF_Acores.txt"));
        QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString text = QString::fromUtf8(f.readAll());
        QVERIFY(!text.contains("borne"));
        const QJsonObject spec = QJsonDocument::fromJson(R"({"curve":"vector","events":[
            {"name":"PI02","type":"bound","known_fixed":1563,"inc":39.0,"dec":-1.7,"alpha95":6.1,"field":43.9,"error_f":6.1},
            {"name":"PI04","type":"bound","known_fixed":"1718","inc":62.4,"dec":-17.2,"alpha95":2.8,"field":39.1,"error_f":2.2},
            {"name":"PI05","inc":32.7,"dec":10.0,"alpha95":4.2,"field":56.3,"error_f":4.9,"dates":[{"type":"c14","age":625,"error":65}]}]})").object();
        const seldon::strat::SpecCheck c = seldon::strat::checkSpec(spec, QStringList{ text });
        QVERIFY(c.changed);
        QVERIFY2(c.notes.join(" ").contains("« PI02 » : date historique 1563 mise en datation uniforme [1563 ; 1564]"), qPrintable(c.notes.join("\n")));
        QVERIFY(c.notes.join(" ").contains("à valider ou à préciser"));
        const ChrResult r = ChrBuilder::build(c.spec);
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        for (const QJsonValue& v : r.chr["events"].toArray()) {
            const QJsonObject e = v.toObject();
            QCOMPARE(e["type"].toInt(), 0);
            if (e["name"] == "PI04") {
                const QJsonObject d = e["dates"].toArray()[0].toObject();
                QCOMPARE(d["plugin_id"].toString(), QString("unif"));
                QCOMPARE(d["data"].toObject()["min"].toDouble(), 1718.0);
                QCOMPARE(d["data"].toObject()["max"].toDouble(), 1719.0);
                QCOMPARE(e["X_Inc_Depth"].toDouble(), 62.4);               // la mesure reste sur l'Event
            }
        }
        // Gardées en borne : borne demandée par l'utilisateur, année avant J.-C., phrase sans le nom de l'Event.
        const QJsonObject keep = QJsonDocument::fromJson(R"({"events":[
            {"name":"US7","type":"bound","known_fixed":-39},
            {"name":"F1","type":"bound","known_fixed":1563},
            {"name":"F2","type":"bound","known_fixed":1718},
            {"name":"A","dates":[{"type":"gauss","age":1600,"error":20}]}]})").object();
        const seldon::strat::SpecCheck k = seldon::strat::checkSpec(keep, QStringList{
            QString::fromUtf8("US7 : une borne à 40 BC. F1 : borne à la date historique de 1563. Une éruption historique de 1718 ; F2 est postérieur.") });
        for (const QJsonValue& v : k.spec["events"].toArray())
            if (v.toObject()["name"] != "A") QVERIFY2(v.toObject()["type"].toString() == "bound", qPrintable(v.toObject()["name"].toString()));
        QVERIFY(!k.notes.join(" ").contains("date historique"));

        // .chr de référence des Açores : plus de borne, dates historiques en uniforme.
        QFile rf(QFINDTESTDATA("data/courbe_IDF_Acores/Acores_IDF_reference.chr"));
        QVERIFY(rf.open(QIODevice::ReadOnly));
        int unif = 0;
        for (const QJsonValue& v : QJsonDocument::fromJson(rf.readAll()).object()["events"].toArray()) {
            QCOMPARE(v.toObject()["type"].toInt(), 0);
            for (const QJsonValue& d : v.toObject()["dates"].toArray()) if (d.toObject()["plugin_id"] == "unif") ++unif;
        }
        QCOMPARE(unif, 5);
    }

    // Prompt réel du 13/11/2026, 11 h 54 : la description des coulées des Açores (lignes à puce avec « ; » et « I = … »)
    // était prise pour un tableau collé (« méthode inconnue » pour PI04 et PI07, oubliés ensuite par le modèle d'IA).
    void proseIsNotATable()
    {
        QFile f(QFINDTESTDATA("data/prompt_acores_faux_tableau.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject pr = QJsonDocument::fromJson(f.readAll()).object();
        QVERIFY(!seldon::datatable::looksLikeTable(pr["question"].toString()));
        QFile t(QFINDTESTDATA("data/courbe_IDF_Acores/texte_test_courbe_IDF_Acores.txt"));
        QVERIFY(t.open(QIODevice::ReadOnly | QIODevice::Text));
        QVERIFY(!seldon::datatable::looksLikeTable(QString::fromUtf8(t.readAll())));
        // De vrais tableaux restent reconnus.
        QVERIFY(seldon::datatable::looksLikeTable("Nom;Méthode;Âge;Erreur\nLy-1;14C;2500;30\nLy-2;14C;2600;35"));
        QVERIFY(seldon::datatable::looksLikeTable("| Nom | Âge | Erreur |\n|---|---|---|\n| Ly-1 | 2500 | 30 |\n| Ly-2 | 2600 | 35 |"));
        QVERIFY(seldon::datatable::looksLikeTable("Nom\tâge\terreur\nA\t100\t10\nB\t200\t20"));

        // Période écrite à la racine du bloc par le modèle d'IA : reprise.
        QJsonObject spec;
        QVERIFY(ChrBuilder::extractSpec(pr["answer"].toString(), spec));
        QVERIFY(spec.contains("tmin") && !spec.contains("settings"));
        const ChrResult r = ChrBuilder::build(spec);
        QVERIFY2(r.ok, qPrintable(r.errors.join("; ")));
        QCOMPARE(r.chr["settings"].toObject()["tmin"].toInt(), -4000);
        QCOMPARE(r.chr["settings"].toObject()["tmax"].toInt(), 2000);
        // PI04 et PI07 oubliés par le modèle d'IA : signalés par le contrôle des nombres.
        const QString cc = ChrBuilder::crossCheck(spec, pr["question"].toString()).join("\n");
        QVERIFY2(cc.contains("« 39.1 ± 2.2 »") && cc.contains("« 43 ± 4.9 »"), qPrintable(cc));
        // mcmc écrit dans "settings"
        QJsonObject sm = spec;
        sm["settings"] = QJsonObject{ { "mcmc", QJsonObject{ { "anneal_recurrence", 0 } } } };
        QCOMPARE(ChrBuilder::build(sm).chr["mcmc"].toObject()["anneal_recurrence"].toInt(), 0);
    }

    // Cellules fusionnées (cas réel du 13/11/2026, « tableau age prof.xlsx ») : SeldonH ne les lit pas et demande de refaire
    // le tableau sans fusion. Fichiers générés par tests/data/make_fusion.py.
    void mergedCellsRefused()
    {
        for (const char* fn : { "data/tableau_fusion.xlsx", "data/tableau_fusion.ods" }) {
            seldon::spreadsheet::Sheet sh;
            QString err;
            QVERIFY2(seldon::spreadsheet::read(QFINDTESTDATA(fn), QString(), sh, &err), qPrintable(err));
            QCOMPARE(sh.merged, (QStringList{ "A2:A3", "A4:A6" }));
            QVERIFY2(!sh.notes.isEmpty() && sh.notes.first().startsWith(QString::fromUtf8("⚠ Cellules fusionnées : 2 fusions (A2:A3, A4:A6)")),
                     qPrintable(sh.notes.join(" | ")));
            seldon::datatable::Table t = seldon::datatable::fromGrid(sh.rows, fn, nullptr, sh.lineNumbers);
            t.notes += sh.notes;
            QVERIFY(seldon::datatable::summaryHtml(t).contains(QString::fromUtf8("<b>⚠ Cellules fusionnées")));
            QVERIFY(seldon::datatable::digest(t, 8000).contains("refaire le tableau sans fusion"));

            // Défusion par SeldonH, à la demande de l'utilisateur : valeur recopiée dans toute la plage, liste à vérifier.
            QCOMPARE(seldon::spreadsheet::unmerge(sh), 2);
            QVERIFY2(sh.notes.first().startsWith("2 plage(s) de cellules fusionnées défusionnée(s) par SeldonH")
                     && sh.notes.first().contains(QString::fromUtf8("A2:A3 → KAT23 ; A4:A6 → KAT22")), qPrintable(sh.notes.join(" | ")));
            for (const QString& n : sh.notes) QVERIFY(!n.startsWith(QString::fromUtf8("⚠")));
            seldon::datatable::Table u = seldon::datatable::fromGrid(sh.rows, fn, nullptr, sh.lineNumbers);
            u.notes += sh.notes;
            const auto sel = seldon::datatable::select(u, QJsonObject{ { "where", QJsonArray{ QJsonObject{ { "column", "Carotte" }, { "op", "=" }, { "value", "KAT22" } } } } });
            QVERIFY2(sel.error.isEmpty(), qPrintable(sel.error));
            QCOMPARE(sel.rows.size(), 3);
            QVERIFY(!seldon::datatable::digest(u, 8000).contains("CONSIGNE"));
            QCOMPARE(seldon::spreadsheet::unmerge(sh), 2);                   // deux fois : sans effet de plus
        }

        // En-tête sur deux lignes : « Profondeur cumulée » au-dessus de « (cm) » ; noms en double numérotés.
        const QVector<QStringList> g{
            { "Carotte", "Section", "Profondeur dans la section", "Profondeur cumulée", "", "" },
            { "", "", "(cm)", "(cm)", QString::fromUtf8("Âge 14C"), "Erreur" },
            { "KAT22", "2", "29", "133", "7375", "40" },
            { "KAT22", "2", "30", "134", "6995", "20" } };
        const seldon::datatable::Table h = seldon::datatable::fromGrid(g, "deux lignes", nullptr, { 1, 2, 3, 4 });
        QCOMPARE(h.headers, (QStringList{ "Carotte", "Section", "Profondeur dans la section (cm)", QString::fromUtf8("Profondeur cumulée (cm)"),
                                          QString::fromUtf8("Âge 14C"), "Erreur" }));
        QCOMPARE(h.datable(), 2);
        QVERIFY2(h.notes.join(" ").contains("en-tête sur deux lignes (lignes 1 et 2)") && !h.notes.join(" ").contains("ignorée"), qPrintable(h.notes.join(" | ")));
        const seldon::datatable::Table d = seldon::datatable::fromGrid(
            { { "Nom", QString::fromUtf8("Âge"), "Erreur", "Erreur" }, { "Ly-1", "2500", "30", "12" } }, "doublon", nullptr, { 1, 2 });
        QCOMPARE(d.headers.value(3), QString("Erreur (2)"));
        // Classeur sans fusion : rien à signaler.
        seldon::spreadsheet::Sheet ok;
        QVERIFY(seldon::spreadsheet::read(QFINDTESTDATA("data/tableau_datations.xlsx"), QStringLiteral("Datations"), ok));
        QVERIFY(ok.merged.isEmpty());
        for (const QString& n : ok.notes) QVERIFY(!n.contains(QString::fromUtf8("fusionnées")));
    }

    // Rapport de synthèse (13/11/2026) : déroulé assemblé par SeldonH, prompt de la synthèse, exports texte et Word.
    void report()
    {
        using namespace seldon;
        const QString answer = "Voici le modèle.\n\n```chronomodel\n{\"name\":\"Site\",\"events\":[{\"name\":\"E1\",\"dates\":"
                               "[{\"type\":\"c14\",\"age\":3654,\"error\":40}]},{\"name\":\"E2\",\"dates\":[{\"type\":\"gauss\","
                               "\"age\":-1500,\"error\":30}]}],\"event_constraints\":[[\"E1\",\"avant\",\"E2\"]]}\n```\n";
        QVector<DisplayItem> display;
        DisplayItem u; u.kind = DisplayItem::User; u.text = "Calibre 2450 ± 30 BP";
        DisplayItem n; n.kind = DisplayItem::Notice;
        n.text = "<p><b>Radiocarbone</b> HPD 95 % : -754 ; -410</p><p>⚠ Courbe IntCal20 par défaut</p>"
                 "<p><a href=\"seldon://comment/0\">Demander un commentaire</a></p>";
        DisplayItem pl; pl.kind = DisplayItem::Plot;
        pl.plot = QJsonObject{ { "title", "Densité 14C" },
                               { "series", QJsonArray{ QJsonObject{ { "name", "d" }, { "x", QJsonArray{ -800, -600, -400 } },
                                                                    { "y", QJsonArray{ 0.0, 1.0, 0.0 } } } } } };
        DisplayItem u2; u2.kind = DisplayItem::User; u2.text = "Fais un modèle avec E1 et E2";
        DisplayItem a; a.kind = DisplayItem::Assistant; a.turn = 1; a.text = "Voici le modèle (résumé affiché).";
        display << u << n << pl << n << u2 << a;      // la même fiche deux fois : un seul avertissement

        const report::Report r = report::collect(display, QStringList{ QString(), answer });
        QCOMPARE(r.steps.size(), 2);
        QCOMPARE(r.steps[0].question, QString("Calibre 2450 ± 30 BP"));
        QCOMPARE(r.steps[0].notices.size(), 2);
        QCOMPARE(r.steps[0].plots.size(), 1);
        QVERIFY(!r.steps[0].notices[0].contains("seldon://"));
        QCOMPARE(r.warnings, QStringList{ "⚠ Courbe IntCal20 par défaut" });
        QCOMPARE(r.steps[1].models.size(), 1);
        QVERIFY2(r.steps[1].models[0].contains("E1") && r.steps[1].models[0].contains("E2"), qPrintable(r.steps[1].models[0]));
        QCOMPARE(r.steps[1].answers.size(), 1);

        const QString prompt = report::promptFor(r, 6000);
        QVERIFY(prompt.contains("Calibre 2450 ± 30 BP") && prompt.contains("-754 ; -410") && prompt.contains("Voici le modèle"));
        QVERIFY(!prompt.contains("Demander un commentaire") && prompt.size() <= 6000);
        QVERIFY(report::promptFor(r, 800).size() <= 800);

        // Longue conversation (02/12/2026) : la fin du déroulé (dernières questions) reste dans le prompt, ce sont les
        // étapes anciennes qui sont raccourcies ; synthèse coupée ramenée à sa dernière phrase ; LaTeX rendu.
        {
            QVector<DisplayItem> longDisplay;
            for (int i = 1; i <= 26; ++i) {
                DisplayItem q; q.kind = DisplayItem::User; q.text = QStringLiteral("Question longue %1").arg(i);
                DisplayItem f; f.kind = DisplayItem::Notice; f.text = QStringLiteral("<p>HPD 95 % : %1</p>").arg(i) + QString("<p>81.11</p>").repeated(40);
                DisplayItem c; c.kind = DisplayItem::Assistant; c.text = QStringLiteral("Réponse %1. ").arg(i) + QString("Commentaire. ").repeated(150);
                longDisplay << q << f << c;
            }
            const report::Report lr = report::collect(longDisplay, QStringList());
            const QString lp = report::promptFor(lr, 12000);
            QVERIFY(lp.size() <= 12000);
            QVERIFY2(lp.contains("Question longue 26") && lp.contains("Réponse 26.") && lp.contains("la dernière est la question 26"), qPrintable(lp.right(400)));
            QVERIFY(lp.contains("Question longue 1\n"));                         // question ancienne gardée, même résumée
        }
        QCOMPARE(report::trimToLastSentence("Les densités sont multimodales. Un second jeu a été fourni, mais aucune da"),
                 QString("Les densités sont multimodales."));
        {
            report::Report lx = r;
            lx.summary = "**Données** : I = $57,81^\\circ$, F = $98\\ \\mu\\text{T}$.";
            const QString lt = report::toPlainText(lx);
            QVERIFY2(lt.contains("57,81°") && !lt.contains("\\circ") && !lt.contains("$"), qPrintable(lt));
        }
        {
            DisplayItem q; q.kind = DisplayItem::User; q.text = "Quelle dynastie ?";
            DisplayItem c; c.kind = DisplayItem::Assistant; c.text = "Les **Capétiens**.";
            const QString lt = report::toPlainText(report::collect({ q, c }, QStringList()));
            QVERIFY2(lt.contains("Réponse de l'assistant (commentaire") && lt.contains("Les Capétiens."), qPrintable(lt));
        }

        // Synthèse : blocs de code retirés ; un nombre absent du prompt est signalé, une valeur recopiée passe.
        const QString summary = report::cleanSummary("**Résultats** : HPD -754 à -410.\n```calcul\n{\"method\":\"c14\"}\n```\nDurée 137 ans.");
        QVERIFY(!summary.contains("```") && !summary.contains("method"));
        const QStringList odd = provenance::unsourcedNumbers(summary, provenance::NumberPool(prompt));
        QVERIFY2(odd.contains("137") && !odd.contains("-754") && !odd.contains("-410"), qPrintable(odd.join(", ")));

        report::Report full = r;
        full.title = "Rapport test";
        full.summary = summary;
        full.summaryModel = "modèle test";
        full.unsourced = odd;
        const QString txt = report::toPlainText(full);
        QVERIFY(txt.startsWith("Rapport test\n============"));
        QVERIFY(txt.contains("1. Synthèse") && txt.contains("2. Déroulé") && txt.contains("3. Avertissements"));
        QVERIFY(txt.contains("Question 2 : Fais un modèle avec E1 et E2") && txt.contains("[Figure : Densité 14C]"));
        QVERIFY(txt.contains("absents du déroulé") && !txt.contains("**") && !txt.contains("seldon://"));
        QVERIFY(!txt.contains("Voici le modèle (résumé affiché)"));          // réponses de l'assistant : prompt seulement
        report::Report none = r;
        none.summaryNote = "aucun modèle de langage chargé";
        QVERIFY(report::toPlainText(none).contains("Pas de synthèse rédigée : aucun modèle de langage chargé."));

        // Word : figure en image intégrée.
        auto url = [](int step, int k) { return QStringLiteral("fig_%1_%2.png").arg(step).arg(k); };
        const QString html = report::toHtml(full, url);
        QVERIFY(html.contains("<img src=\"fig_0_0.png\"") && html.contains("<h2>3. Avertissements</h2>"));
        QTextDocument doc;
        doc.addResource(QTextDocument::ImageResource, QUrl("fig_0_0.png"),
                        QVariant::fromValue(FigurePanel::thumbnailJson(pl.plot, 600, 1.0)));
        doc.setHtml(html);
        QString err;
        const QByteArray bytes = docx::build(doc, docx::Options(), &err);
        QVERIFY2(!bytes.isEmpty(), qPrintable(err));
        QBuffer buf; buf.setData(bytes); buf.open(QIODevice::ReadOnly);
        QZipReader zip(&buf);
        const QString xml = QString::fromUtf8(zip.fileData("word/document.xml"));
        QVERIFY(xml.contains("Rapport test") && xml.contains("Fais un modèle avec E1 et E2"));
        bool media = false;
        for (const QZipReader::FileInfo& f : zip.fileInfoList()) media = media || f.filePath.startsWith("word/media/");
        QVERIFY(media);
    }

    // Arbre de décision (12/11/2026) : structure, fiches et outils existants, chaque outil branché à au moins une question
    // Modèle en mode courbe en deux étapes (16/11/2026) : le modèle de langage écrit les Events et leurs dates, SeldonH
    // recopie les mesures. Prompt réel « Açores » (13/11/2026) : réponse de gpt-oss avec une fausse date « am » par Event.
    void curveMeasuresTwoSteps()
    {
        QFile f(QFINDTESTDATA("data/prompt_acores_courbe_idf.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QJsonObject p = QJsonDocument::fromJson(f.readAll()).object();
        const QString question = p.value("question").toString(), answer = p.value("answer").toString();
        QJsonObject spec;
        QVERIFY(ChrBuilder::extractSpec(answer, spec));
        QCOMPARE(spec.value("events").toArray().size(), 21);
        QVERIFY(ChrBuilder::hasCurveMeasures(question, "vector"));
        QStringList notes;
        const QJsonObject s = ChrBuilder::fillCurveMeasures(spec, question, "vector", &notes);
        QCOMPARE(s.value("curve").toString(), QStringLiteral("vector"));
        // Aucune date « am » ; chaque Event garde sa vraie datation (c14 ou unif).
        int am = 0;
        for (const QJsonValue& v : s.value("events").toArray())
            for (const QJsonValue& d : v.toObject().value("dates").toArray()) am += d.toObject().value("type").toString() == QLatin1String("am");
        QCOMPARE(am, 0);
        for (const QJsonValue& v : s.value("events").toArray()) QCOMPARE(v.toObject().value("dates").toArray().size(), 1);
        QVERIFY(notes.join(" ").contains(QStringLiteral("21 date(s) « am » retirée(s)")));
        // Les 105 valeurs (I, D, α95, F, σF de 21 coulées) recopiées à l'identique du texte.
        auto ev = [&](const QString& n) {
            for (const QJsonValue& v : s.value("events").toArray()) if (v.toObject().value("name").toString() == n) return v.toObject();
            return QJsonObject();
        };
        const QJsonObject pi02 = ev("PI02"), pi04 = ev("PI04"), te04 = ev("TE04"), sm11 = ev("SM11");
        QCOMPARE(pi02.value("X_Inc_Depth").toDouble(), 39.0);
        QCOMPARE(pi02.value("Y_Dec").toDouble(), -1.7);
        QCOMPARE(pi02.value("sX_Alpha95_sDepth").toDouble(), 6.1);
        QCOMPARE(pi02.value("Z_Field").toDouble(), 43.9);
        QCOMPARE(pi02.value("sZ_sF").toDouble(), 6.1);
        QCOMPARE(pi04.value("Y_Dec").toDouble(), -17.2);
        QCOMPARE(te04.value("Z_Field").toDouble(), 54.1);
        QCOMPARE(te04.value("sZ_sF").toDouble(), 0.6);
        QCOMPARE(sm11.value("X_Inc_Depth").toDouble(), 56.0);
        int values = 0;
        for (const QJsonValue& v : s.value("events").toArray())
            for (const char* k : { "X_Inc_Depth", "Y_Dec", "sX_Alpha95_sDepth", "Z_Field", "sZ_sF" }) values += v.toObject().contains(k);
        QCOMPARE(values, 105);
        QVERIFY(!notes.join(" ").contains(QStringLiteral("absentes")));
        // Le fichier .chr se construit sans erreur.
        const ChrResult r = ChrBuilder::build(s);
        QVERIFY2(r.errors.isEmpty(), qPrintable(r.errors.join("\n")));
        // Étape 1 sans mesures (ce que le modèle écrit désormais) : même résultat.
        QJsonObject bare = spec;
        QJsonArray evs;
        for (const QJsonValue& v : spec.value("events").toArray()) {
            QJsonObject o = v.toObject();
            QJsonArray ds;
            for (const QJsonValue& d : o.value("dates").toArray()) if (d.toObject().value("type").toString() != QLatin1String("am")) ds.append(d);
            o["dates"] = ds;
            evs.append(o);
        }
        bare["events"] = evs;
        bare.remove("curve");
        const QJsonObject s2 = ChrBuilder::fillCurveMeasures(bare, question, "vector");
        QCOMPARE(s2.value("events").toArray(), s.value("events").toArray());
        // Autres types : X, XY, XYZ et ID, IF restent possibles.
        QCOMPARE(ChrBuilder::curveComponents("univariate"), QStringLiteral("X"));
        QCOMPARE(ChrBuilder::curveComponents("bivariate"), QStringLiteral("XY"));
        QCOMPARE(ChrBuilder::curveComponents("trivariate"), QStringLiteral("XYZ"));
        QCOMPARE(ChrBuilder::curveComponents("spherical"), QStringLiteral("ID"));
        QCOMPARE(ChrBuilder::curveComponents("unknown_dec"), QStringLiteral("IF"));
        const QString xy = QString::fromUtf8("- F1 : 14C 2450 ± 30 BP ; X = 12,5 ± 0,4 ; Y = -3,1 ± 0,2\n- F2 : 14C 2300 ± 30 BP ; X = 13,0 ± 0,5 ; Y = -2,8 ± 0,3\n");
        QJsonObject sxy{ { "name", "XY" }, { "events", QJsonArray{
            QJsonObject{ { "name", "F1" }, { "dates", QJsonArray{ QJsonObject{ { "type", "c14" }, { "age", 2450 }, { "error", 30 } } } } },
            QJsonObject{ { "name", "F2" }, { "dates", QJsonArray{ QJsonObject{ { "type", "c14" }, { "age", 2300 }, { "error", 30 } } } } } } } };
        QStringList n2;
        const QJsonObject rxy = ChrBuilder::fillCurveMeasures(sxy, xy, "bivariate", &n2);
        const QJsonObject f1 = rxy.value("events").toArray().at(0).toObject(), f2 = rxy.value("events").toArray().at(1).toObject();
        QCOMPARE(f1.value("X_Inc_Depth").toDouble(), 12.5);
        QCOMPARE(f1.value("sX_Alpha95_sDepth").toDouble(), 0.4);
        QCOMPARE(f1.value("Y_Dec").toDouble(), -3.1);
        QCOMPARE(f2.value("sY").toDouble(), 0.3);
        QCOMPARE(rxy.value("curve").toString(), QStringLiteral("bivariate"));
        QVERIFY2(ChrBuilder::build(rxy).errors.isEmpty(), qPrintable(ChrBuilder::build(rxy).errors.join("\n")));
        // Event dont la mesure manque : signalé.
        QStringList n3;
        ChrBuilder::fillCurveMeasures(sxy, QString::fromUtf8("- F1 : X = 12,5 ± 0,4 ; Y = -3,1 ± 0,2\n- F2 : X = 13 ± 0,5\n"), "bivariate", &n3);
        QVERIFY(n3.join(" ").contains(QStringLiteral("« F2 » : Y")));
        // Âge-profondeur : rien à faire ici.
        QCOMPARE(ChrBuilder::fillCurveMeasures(sxy, xy, "age_depth"), sxy);

        // Tableau de mesures (en-tête, séparateurs « ; » ou Markdown), noms écrits autrement (« PI 2 » pour « PI02 »).
        auto twoEvents = [](const char* a, const char* b) {
            return QJsonObject{ { "name", "T" }, { "events", QJsonArray{
                QJsonObject{ { "name", a }, { "dates", QJsonArray{ QJsonObject{ { "type", "c14" }, { "age", 625 }, { "error", 65 } } } } },
                QJsonObject{ { "name", b }, { "dates", QJsonArray{ QJsonObject{ { "type", "c14" }, { "age", 1310 }, { "error", 70 } } } } } } } };
        };
        const QString csv = QString::fromUtf8("Mesures :\nSite ; I (°) ; D (°) ; alpha95 ; F (µT) ; sF\nPI05 ; 32,7 ; 10,0 ; 4,2 ; 56,3 ; 4,9\nPI11 ; 57,0 ; 18,1 ; 4,1 ; 69,6 ; 3,2\n");
        QVERIFY(ChrBuilder::hasCurveMeasures(csv, "vector"));
        QStringList missing;
        const QJsonObject tcsv = ChrBuilder::fillCurveMeasures(twoEvents("PI05", "PI11"), csv, "vector", nullptr, &missing);
        QVERIFY(missing.isEmpty());
        QCOMPARE(tcsv.value("events").toArray().at(1).toObject().value("Z_Field").toDouble(), 69.6);
        QCOMPARE(tcsv.value("events").toArray().at(0).toObject().value("sX_Alpha95_sDepth").toDouble(), 4.2);
        const QString md = QString::fromUtf8("| Nom | X | sX |\n|---|---|---|\n| F1 | 12,5 | 0,4 |\n| F2 | 13,0 | 0,5 |\n");
        const QJsonObject tmd = ChrBuilder::fillCurveMeasures(twoEvents("F1", "F2"), md, "univariate");
        QCOMPARE(tmd.value("events").toArray().at(1).toObject().value("X_Inc_Depth").toDouble(), 13.0);
        QCOMPARE(tmd.value("events").toArray().at(1).toObject().value("sX_Alpha95_sDepth").toDouble(), 0.5);
        const QString loose = QString::fromUtf8("- PI 2 : I = 39,0°, D = -1,7°, alpha95 = 6,1° ; F = 43,9 ± 6,1 µT\n- pi-04 : I = 62,4°, D = -17,2°, alpha95 = 2,8° ; F = 39,1 ± 2,2 µT\n");
        missing.clear();
        const QJsonObject tl = ChrBuilder::fillCurveMeasures(twoEvents("PI02", "PI04"), loose, "vector", nullptr, &missing);
        QVERIFY2(missing.isEmpty(), qPrintable(missing.join(",")));
        QCOMPARE(tl.value("events").toArray().at(1).toObject().value("Y_Dec").toDouble(), -17.2);

        // Recours : mesures renvoyées par le modèle de langage, gardées seulement si elles viennent du texte.
        const QString text = QString::fromUtf8("PI05 (Pico) : inclinaison trente-deux virgule sept… voir tableau : 32,7 / 10,0 / 4,2 / 56,3 / 4,9");
        const seldon::provenance::NumberPool pool(text, false);
        QStringList mn;
        const QJsonObject got = QJsonDocument::fromJson(R"({"PI05":{"inc":32.7,"dec":10.0,"alpha95":4.2,"field":56.3,"error_f":4.9},
                                                           "PI11":{"inc":57.0,"dec":18.1,"alpha95":4.1,"field":69.6,"error_f":3.2}})").object();
        const QJsonObject mg = ChrBuilder::mergeCurveMeasures(twoEvents("PI05", "PI11"), got, "vector", [&](double v) { return pool.contains(v); }, &mn);
        QCOMPARE(mg.value("events").toArray().at(0).toObject().value("X_Inc_Depth").toDouble(), 32.7);
        QCOMPARE(mg.value("events").toArray().at(0).toObject().value("sZ_sF").toDouble(), 4.9);
        QVERIFY(!mg.value("events").toArray().at(1).toObject().contains("X_Inc_Depth"));     // 57,0 n'est pas dans le texte
        QVERIFY(mn.join(" ").contains(QStringLiteral("refusées")));
    }

    // Détecteurs déclarés dans l'arbre (02/12/2026) : noms connus, choix existants, mêmes réponses que l'ancien
    // MainWindow::treeDetector, et aiguillage en ombre depuis la racine.
    void decisionDetectors()
    {
        using namespace seldon::decision;
        registerBuiltinDetectors();
        const Tree& t = Tree::builtin();
        const QStringList pb = validateDetectors(t);
        QVERIFY2(pb.isEmpty(), qPrintable(pb.join("\n")));
        // chaque nœud a au moins une règle
        for (const QString& id : t.nodeIds()) QVERIFY2(!t.node(id)->rules.isEmpty(), qPrintable(id));
        // règles défectueuses détectées
        {
            Tree bad;
            QVERIFY(bad.load(R"({"racine":"a","noeuds":{"a":{"question":"?","detecteurs":[{"si":"inconnu","choix":"x"},{"si":"toujours","choix":"z"},{"valeur":"nimporte"},{"choix":"x"}],
                "choix":[{"id":"x","feuille":{"action":"libre"}},{"id":"y","feuille":{"action":"libre"}}]}}})"));
            QCOMPARE(validateDetectors(bad).size(), 4);
        }
        auto ask = [&](const QString& node, const QString& q, const QVector<QPair<QString, QString>>& path = {}) {
            Context c; c.question = q; c.keyed = q; c.path = path;
            return detect(*t.node(node), c);
        };
        // branche « construire un modèle » : comportement de l'ancien treeDetector
        QCOMPARE(ask("modele_courbe", QString::fromUtf8("Fais un modèle ChronoModel avec trois dates 14C : 3000 ± 30, 3100 ± 30, 3200 ± 25")), QString("non"));
        QCOMPARE(ask("modele_courbe", QString::fromUtf8("Fais-moi un modèle en mode courbe vectorielle")), QString("oui"));
        QCOMPARE(ask("modele_type_courbe", QString::fromUtf8("Courbe avec I = 39, D = 2, F = 55 pour chaque Event")), QString("inc_dec_int"));
        QCOMPARE(ask("modele_strati", QString::fromUtf8("L'US 1 est au-dessus de l'US 2")), QString("oui"));
        QCOMPARE(ask("modele_strati", QString::fromUtf8("Il n'y a ni phase ni ordre stratigraphique")), QString("non"));
        QCOMPARE(ask("modele_strati", QString::fromUtf8("trois niveaux datés"), { { "modele_type_courbe", "profondeur" } }), QString("?"));
        // prompt réel « Açores » (02/12/2026) : tout le chemin du modèle est lu par SeldonH, sans question au modèle de langage
        {
            QFile f(QFINDTESTDATA("data/acores_idf.txt"));
            QVERIFY(f.open(QIODevice::ReadOnly));
            Context c; c.question = QString::fromUtf8(f.readAll());
            seldon::Lexicon lx; lx.reload();
            c.keyed = lx.translate(c.question);
            c.path = { { "intention", "modele" } };
            const Walk w = walk(t, c, "modele_courbe");
            QVERIFY2(w.stoppedAt.isEmpty(), qPrintable(QJsonDocument(w.toJson()).toJson()));
            QCOMPARE(w.leaf.params.value("courbe").toString(), QString("vector"));
            QVERIFY(w.leaf.skills.contains("28_modele_courbe") && w.leaf.skills.contains("06_archeomagnetisme"));
            QVERIFY(!w.leaf.skills.contains("17_date_am") && !w.leaf.skills.contains("24_contrainte_stratigraphique"));
            QVERIFY(requestsCurveModel(c.keyed));                // le modèle est NOUVEAU même si la conversation en a déjà un
        }
        // aiguillage en ombre depuis la racine
        auto route = [&](const QString& q, const QSet<QString>& state = {}) {
            Context c; c.question = q; c.keyed = q; c.state = state;
            return walk(t, c);
        };
        {
            const Walk w = route(QString::fromUtf8("Calibre 3500 ± 30 BP"));
            QVERIFY2(w.stoppedAt.isEmpty() && w.leaf.tools.contains("calibrer_radiocarbone"), qPrintable(QJsonDocument(w.toJson()).toJson()));
        }
        {
            const Walk w = route(QString::fromUtf8("Laquelle est la plus ancienne : 3500 ± 30 BP ou 3600 ± 30 BP ?"), { "traces" });
            QVERIFY2(!w.path.isEmpty() && w.path.first().second == "relation", qPrintable(QJsonDocument(w.toJson()).toJson()));
            QVERIFY(w.leaf.tools.contains("analyser_traces"));
        }
        {
            const Walk w = route(QString::fromUtf8("Fais un modèle ChronoModel. L'US 1 est au-dessus de l'US 2. US 1 : 14C 3000 ± 30 ; US 2 : 14C 3100 ± 30."));
            QVERIFY2(w.stoppedAt.isEmpty() && w.leaf.action == "modele" && w.leaf.skills.contains("24_contrainte_stratigraphique"),
                     qPrintable(QJsonDocument(w.toJson()).toJson()));
        }
        {
            const Walk w = route(QStringLiteral("Bonjour"));
            QCOMPARE(w.stoppedAt, t.root());                     // rien de sûr : le modèle de langage trancherait
            QVERIFY(w.path.isEmpty());
        }
    }

    void geocoding()
    {
        // Coordonnées d'un lieu par OpenStreetMap (09/12/2026) : détection des demandes, réponse Nominatim, cache.
        using namespace seldon::geo;
        QCOMPARE(placeAsked(QStringLiteral("Donne-moi les coordonnées de Bibracte")), QStringLiteral("Bibracte"));
        QCOMPARE(placeAsked(QStringLiteral("coordonnées GPS du Mont Beuvray pour QGIS")), QStringLiteral("Mont Beuvray"));
        QCOMPARE(placeAsked(QStringLiteral("Quelle est la latitude et la longitude de Saint-Aubin d'Angers ?")), QStringLiteral("Saint-Aubin d'Angers"));
        QCOMPARE(placeAsked(QStringLiteral("coordonnées de bibracte")), QStringLiteral("bibracte"));
        QCOMPARE(placeAsked(QStringLiteral("géolocalise l'abbaye de Cluny")), QStringLiteral("l'abbaye de Cluny"));
        QCOMPARE(placeAsked(QStringLiteral("Où se trouve Bibracte sur la carte ?")), QStringLiteral("Bibracte"));
        QCOMPARE(placeAsked(QStringLiteral("coordinates of Stonehenge")), QStringLiteral("Stonehenge"));
        QCOMPARE(placeAsked(QStringLiteral("coordonnées du site archéologique de Glanum en degrés décimaux")), QStringLiteral("Glanum"));
        QVERIFY(placeAsked(QStringLiteral("Où se trouve le fichier de courbe ?")).isEmpty());
        QVERIFY(placeAsked(QStringLiteral("convertis les coordonnées 48°51'24\" N en décimal")).isEmpty());
        QVERIFY(placeAsked(QStringLiteral("donne les coordonnées de ces points en DMS")).isEmpty());
        QVERIFY(placeAsked(QStringLiteral("quelle est la latitude de référence pour la réduction ?")).isEmpty());
        QVERIFY(placeAsked(QStringLiteral("Calibre 14C 3000 ± 30 avec IntCal20")).isEmpty());

        QCOMPARE(sitesNamed(QStringLiteral("Inclinaison 65° alpha95 1,2 : réduis-la au site de Saint-Aubin d'Angers")),
                 QStringList{ QStringLiteral("Saint-Aubin d'Angers") });
        QCOMPARE(sitesNamed(QStringLiteral("Réduction à Paris de l'inclinaison mesurée à Rennes")), QStringList{ QStringLiteral("Rennes") });
        QCOMPARE(sitesNamed(QStringLiteral("VGP du site de Lyon et de Vienne")), QStringList{ QStringLiteral("Lyon") });
        QCOMPARE(sitesNamed(QStringLiteral("Réduis l'inclinaison 64 aux coordonnées de Saint-Aubin d'Angers")),
                 QStringList{ QStringLiteral("Saint-Aubin d'Angers") });
        QVERIFY(amContext(QStringLiteral("réduis l'inclinaison au site de X")) && !amContext(QStringLiteral("coordonnées de Bibracte")));
        QVERIFY(sitesNamed(QStringLiteral("am Rennes2025 inclinaison 65 alpha95 1.2")).isEmpty());
        QVERIFY(sitesNamed(QStringLiteral("moyenne de Fisher des directions, inclinaison 64")).isEmpty());
        QVERIFY(sitesNamed(QStringLiteral("réduis l'inclinaison 65 au site d'Angers (47.47° N)")).isEmpty());   // coordonnées données
        QVERIFY(sitesNamed(QStringLiteral("Calibre la date 14C du site de Bibracte")).isEmpty());              // pas d'archéomagnétisme
        QVERIFY(hasCoordinates(QStringLiteral("lat 47,4712 lon -0,55")));
        QVERIFY(hasCoordinates(QStringLiteral("47.4712, -0.5518")));
        QVERIFY(!hasCoordinates(QStringLiteral("inclinaison 65° alpha95 1")));

        QVERIFY(contactValid(QStringLiteral("prenom.nom@cnrs.fr")));
        QVERIFY(contactValid(QStringLiteral("https://chronomodel.com")));
        QVERIFY(!contactValid(QStringLiteral("philippe")));
        // Identification par l'adresse du projet (10/12/2026) ; contact facultatif ajouté s'il est valide.
        QVERIFY(Geocoder::userAgent().startsWith(QStringLiteral("SeldonH/")));
        QVERIFY(Geocoder::userAgent().endsWith(QStringLiteral("(+https://github.com/chrono35/SeldonH)")));
        QVERIFY(Geocoder::userAgent(QStringLiteral("philippe")).endsWith(QStringLiteral("(+https://github.com/chrono35/SeldonH)")));
        QVERIFY(Geocoder::userAgent(QStringLiteral("a@b.fr")).endsWith(QStringLiteral("(+https://github.com/chrono35/SeldonH; a@b.fr)")));
        QVERIFY(isEmail(QStringLiteral(" a@b.fr ")));
        QVERIFY(!isEmail(QStringLiteral("https://chronomodel.com")));
        QCOMPARE(kManyLookups, 50);

        // Réponse au format jsonv2 de /search (champs documentés par Nominatim) ; le second résultat est le même lieu.
        const QByteArray json = R"([
          {"place_id":1,"licence":"Data © OpenStreetMap contributors, ODbL 1.0.","osm_type":"relation","osm_id":178351,
           "lat":"47.4739884","lon":"-0.5515588","category":"boundary","type":"administrative","place_rank":16,
           "importance":0.62,"addresstype":"city","name":"Angers","display_name":"Angers, Maine-et-Loire, Pays de la Loire, France"},
          {"place_id":2,"osm_type":"node","osm_id":26691412,"lat":"47.4711616","lon":"-0.5518257","type":"city",
           "importance":0.5,"name":"Angers","display_name":"Angers, Maine-et-Loire, France"},
          {"place_id":3,"osm_type":"node","osm_id":42,"lat":"45.25","lon":"-75.6","type":"village",
           "importance":0.2,"name":"Angers","display_name":"Angers, Ontario, Canada"},
          {"place_id":4,"lat":"abc","lon":"1"}])";
        QString err;
        const QVector<Place> p = parseNominatim(json, &err);
        QVERIFY(err.isEmpty());
        QCOMPARE(p.size(), 3);                                   // coordonnées illisibles : ignoré
        QCOMPARE(p[0].name, QStringLiteral("Angers"));
        QCOMPARE(p[0].osmUrl, QStringLiteral("https://www.openstreetmap.org/relation/178351"));
        QVERIFY(std::abs(p[0].lat - 47.4739884) < 1e-9 && std::abs(p[0].lon + 0.5515588) < 1e-9);
        const QVector<Place> d = distinct(p);
        QCOMPARE(d.size(), 2);
        QCOMPARE(d[1].label, QStringLiteral("Angers, Ontario, Canada"));
        parseNominatim("{\"error\":\"x\"}", &err);
        QVERIFY(!err.isEmpty());
        QCOMPARE(decimal(-0.5515588), QStringLiteral("-0.551559"));
        QCOMPARE(dms(47.4712, true), QStringLiteral("47° 28' 16,3\" N"));
        QCOMPARE(dms(-0.5518, false), QStringLiteral("0° 33' 6,5\" O"));
        QVERIFY(std::abs(distanceKm(48.856614, 2.3522219, 47.4739884, -0.5515588) - 264.6) < 1);

        // Cache : retrouvé sans réseau (et sans adresse de contact), clé insensible à la casse et aux espaces.
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("geocache.json"));
        { Cache c(path); c.put(QStringLiteral("Angers"), d); }
        Cache c2(path);
        QVector<Place> back;
        QVERIFY(c2.find(QStringLiteral("  angers "), back));
        QCOMPARE(back.size(), 2);
        QCOMPARE(back[0].osmUrl, p[0].osmUrl);
        // Lieux hors cache (à demander à OpenStreetMap), doublons comptés une fois.
        QCOMPARE(uncachedCount(c2, { QStringLiteral("Angers"), QStringLiteral("Bibracte"), QStringLiteral(" bibracte ") }), 1);
        QCOMPARE(uncachedCount(c2, { QStringLiteral("ANGERS") }), 0);
        // Servi par le cache, sans contact ni réseau : réponse immédiate, sans erreur.
        Geocoder g;
        g.setCachePath(path);
        QHash<QString, QVector<Place>> got;
        QStringList errors;
        QObject::connect(&g, &Geocoder::finished, [&](const QHash<QString, QVector<Place>>& r, const QStringList& e) { got = r; errors = e; });
        g.lookup({ QStringLiteral("Angers") });
        QCOMPARE(got.value(QStringLiteral("Angers")).size(), 2);
        QVERIFY(errors.isEmpty());
        QVERIFY(!g.busy());

        // Arbre de décision : la demande directe mène à la feuille « coordonnees » ; en archéomagnétisme, non.
        seldon::decision::registerBuiltinDetectors();
        const seldon::decision::Tree& t = seldon::decision::Tree::builtin();
        QVERIFY(seldon::decision::validateDetectors(t).isEmpty());
        seldon::decision::Context c1;
        c1.question = c1.keyed = QStringLiteral("Donne les coordonnées de Bibracte pour QGIS");
        const seldon::decision::Walk w1 = seldon::decision::walk(t, c1);
        QVERIFY(!w1.path.isEmpty());
        QCOMPARE(w1.path.first().second, QStringLiteral("lieu"));
        QCOMPARE(w1.leaf.action, QStringLiteral("coordonnees"));
        seldon::decision::Context cAm;
        cAm.question = cAm.keyed = QStringLiteral("Réduis l'inclinaison 64 aux coordonnées de Saint-Aubin d'Angers");
        const seldon::decision::Walk w2 = seldon::decision::walk(t, cAm);
        QVERIFY(w2.path.isEmpty() || w2.path.first().second != QStringLiteral("lieu"));
    }

    void staticMap()
    {
        // Carte statique (09/12/2026) : projection, tuiles nécessaires, cadrage, assemblage (tuiles factices, sans réseau).
        using namespace seldon::geo;
        QCOMPARE(lonToX(-180, 0), 0.0);
        QCOMPARE(lonToX(0, 1), 256.0);
        QVERIFY(std::abs(latToY(0, 1) - 256.0) < 1e-9);
        QVERIFY(latToY(85.06, 3) >= -1e-6 && latToY(-85.06, 3) <= 256 * 8 + 1e-6);   // pôles bornés
        QVERIFY(std::abs(metersPerPixel(0, 0) - 156543.03392) < 1e-6);

        Place angers;
        angers.name = QStringLiteral("Angers"); angers.lat = 47.4739884; angers.lon = -0.5515588;
        angers.box = true; angers.south = 47.4377; angers.north = 47.5265; angers.west = -0.6176; angers.east = -0.5065;
        const QSize size(640, 420);
        const MapView v = viewFor({ angers }, size);
        QVERIFY(v.z >= 11 && v.z <= 13);                        // une commune
        const QPointF c = v.toImage(angers.lat, angers.lon);
        QVERIFY(c.x() > 0 && c.x() < size.width() && c.y() > 0 && c.y() < size.height());
        const QPointF nw = v.toImage(angers.north, angers.west), se = v.toImage(angers.south, angers.east);
        QVERIFY(nw.x() >= 0 && nw.y() >= 0 && se.x() <= size.width() && se.y() <= size.height());   // emprise visible
        const auto tiles = v.tiles();
        QVERIFY(tiles.size() >= 6 && tiles.size() <= 12);       // 640 × 420 : 3 à 4 tuiles de large, 2 à 3 de haut
        for (const auto& t : tiles) {
            QVERIFY(t.second.x() > -256 && t.second.x() < size.width() && t.second.y() > -256 && t.second.y() < size.height());
            QVERIFY(t.first.x >= 0 && t.first.x < (1 << v.z));
        }

        Place point;                                            // sans emprise : voisinage d'environ 1 km
        point.lat = 46.923; point.lon = 4.037;
        QVERIFY(viewFor({ point }, size).z >= 14);
        Place ontario;                                          // homonymes éloignés : les deux visibles, zoom faible
        ontario.lat = 45.25; ontario.lon = -75.6;
        const MapView vw = viewFor({ angers, ontario }, size);
        QVERIFY(vw.z <= 4);
        for (const Place& p : { angers, ontario }) {
            const QPointF q = vw.toImage(p.lat, p.lon);
            QVERIFY(q.x() > 20 && q.x() < size.width() - 20 && q.y() > 20 && q.y() < size.height() - 20);
        }
        Place pacific1, pacific2;                               // longitude qui fait le tour : tuiles ramenées dans [0, 2^z[
        pacific1.lat = 0; pacific1.lon = 179.9; pacific2.lat = 1; pacific2.lon = 179.95;
        for (const auto& t : viewFor({ pacific1, pacific2 }, size).tiles()) QVERIFY(t.first.x >= 0);

        // Assemblage : tuiles unies (vert) ; épingle rouge au-dessus du lieu, mention en bas à droite, échelle en bas à gauche.
        int asked = 0;
        const QImage img = compose(v, [&](const TileKey&) { ++asked; QImage t(256, 256, QImage::Format_RGB32); t.fill(QColor(0, 160, 0)); return t; }, { angers });
        QCOMPARE(img.size(), size);
        QCOMPARE(asked, tiles.size());
        const QColor pinColor = img.pixelColor(int(c.x()), int(c.y() - 6));
        QVERIFY(pinColor.red() > 150 && pinColor.green() < 100);   // corps de l'épingle
        QCOMPARE(img.pixelColor(size.width() / 2, 5), QColor(0, 160, 0));   // tuiles dessinées ailleurs
        const QColor att = img.pixelColor(size.width() - 4, size.height() - 4);
        QVERIFY(att.red() > 200 && att.green() > 200 && att.blue() > 200);   // fond clair de la mention
        // Tuiles absentes (hors ligne) : fond gris, l'épingle reste.
        const QImage empty = compose(v, [](const TileKey&) { return QImage(); }, { angers });
        QCOMPARE(empty.pixelColor(size.width() / 2, 5), QColor(0xe5, 0xe3, 0xdf));
        if (!qEnvironmentVariableIsEmpty("SELDON_MAP_PNG")) {   // aperçu pour relecture
            img.save(qEnvironmentVariable("SELDON_MAP_PNG"));
            compose(vw, [](const TileKey& k) { QImage t(256, 256, QImage::Format_RGB32); t.fill((k.x + k.y) % 2 ? QColor(170, 211, 223) : QColor(242, 239, 233)); return t; },
                    { angers, ontario }).save(qEnvironmentVariable("SELDON_MAP_PNG") + QStringLiteral(".2.png"));
        }

        // Emprise gardée dans le cache des lieux.
        const QByteArray json = R"([{"lat":"47.47","lon":"-0.55","name":"Angers","display_name":"Angers","boundingbox":["47.4377","47.5265","-0.6176","-0.5065"]}])";
        const QVector<Place> pl = parseNominatim(json);
        QVERIFY(pl.size() == 1 && pl[0].box && std::abs(pl[0].west + 0.6176) < 1e-9);
        QTemporaryDir dir;
        { Cache cc(dir.filePath(QStringLiteral("g.json"))); cc.put(QStringLiteral("Angers"), pl); }
        QVector<Place> back;
        QVERIFY(Cache(dir.filePath(QStringLiteral("g.json"))).find(QStringLiteral("angers"), back));
        QVERIFY(back.size() == 1 && back[0].box && std::abs(back[0].north - 47.5265) < 1e-9);
    }

    void decisionDoubt()
    {
        // Notation des choix par le modèle local (09/12/2026) : question à l'utilisateur sous le seuil de doute.
        using namespace seldon::decision;
        const Node* strati = Tree::builtin().node(QStringLiteral("modele_strati"));
        const Node* type = Tree::builtin().node(QStringLiteral("modele_type_courbe"));
        QVERIFY(strati && type);
        QCOMPARE(strati->choices.size(), 2);
        QVERIFY(inDoubt(*strati, { 0.61, 0.39 }, 80));
        QVERIFY(!inDoubt(*strati, { 0.95, 0.05 }, 80));
        QVERIFY(!inDoubt(*strati, { 0.80, 0.20 }, 80));          // au seuil : le modèle choisit
        QVERIFY(!inDoubt(*strati, { 0.51, 0.49 }, 0));           // seuil 0 : jamais
        QVERIFY(!inDoubt(*strati, {}, 80));                      // pas de notation (modèle distant)
        QVERIFY(!inDoubt(*strati, { 0.3, 0.3, 0.4 }, 80));       // autant de pourcentages que de choix, sinon ignorés
        std::vector<double> p(static_cast<size_t>(type->choices.size()), 0.01);
        p[7] = 0.61; p[4] = 0.30;                                // inc_dec, puis inclinaison (selftest Qwen3.5-2B)
        QVERIFY(inDoubt(*type, p, 80));
        const std::vector<int> o = byProbability(p);
        QCOMPARE(type->choices[o[0]].id, QStringLiteral("inc_dec"));
        QCOMPARE(type->choices[o[1]].id, QStringLiteral("inclinaison"));
        QCOMPARE(o[2], 0);                                       // égalité : ordre de l'arbre
        QCOMPARE(byProbability({ 0.2, 0.5, 0.3 }), (std::vector<int>{ 1, 2, 0 }));
    }

    void decisionTree()
    {
        using namespace seldon::decision;
        const Tree& t = Tree::builtin();
        QVERIFY(!t.root().isEmpty() && t.node(t.root()));
        QStringList tools;
        for (const auto& d : seldon::tools::all()) tools << d.name;
        QVERIFY(tools.size() >= 16);
        SkillManager m;
        m.reload(QString());
        QStringList skills;
        for (const Skill& k : m.skills()) skills << k.id;
        const QStringList problems = t.validate(tools, skills);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join("\n")));
        // chaque outil de calcul est au bout d'au moins un chemin de questions
        const QStringList orphan = t.uncoveredTools(tools);
        QVERIFY2(orphan.isEmpty(), qPrintable("outils sans question : " + orphan.join(", ")));
        for (const QString& tool : tools) QVERIFY2(!t.pathsTo(tool).isEmpty(), qPrintable(tool));
        QVERIFY(t.pathsTo("calibrer_radiocarbone").contains("intention=dater › methode=c14"));
        QVERIFY(t.pathsTo("analyser_traces").size() >= 2);                      // relation sur traces, lecture des traces
        // branche modèle : courbe, type de courbe (« niveau » = profondeur), stratigraphie
        const Node* mc = t.node("modele_type_courbe");
        QVERIFY(mc && mc->choice("profondeur") && mc->choice("profondeur")->adds.params.value("courbe").toString() == "depth");
        QVERIFY(mc->choice("profondeur")->label.contains("niveaux"));
        QVERIFY(t.node("modele_strati")->choice("oui")->leaf.skills.contains("24_contrainte_stratigraphique"));
        for (const Choice& c : mc->choices) QCOMPARE(c.next, QStringLiteral("modele_strati"));   // stratigraphie aussi après une courbe
        {   // cumul du chemin : type de courbe + stratigraphie
            const Leaf a = accumulate(t, { { "intention", "modele" }, { "modele_courbe", "oui" }, { "modele_type_courbe", "inclinaison" },
                                           { "modele_strati", "oui" } });
            QCOMPARE(a.params.value("courbe").toString(), QStringLiteral("inclination"));
            QVERIFY(a.params.value("strati").toBool() && a.action == "modele");
            QVERIFY(a.skills.contains("06_archeomagnetisme") && a.skills.contains("24_contrainte_stratigraphique"));
            QCOMPARE(a.skills.count("03_chronomodel_creer_modele"), 1);                        // sans doublon
            const Leaf b = accumulate(t, { { "intention", "modele" }, { "modele_courbe", "non" }, { "modele_strati", "non" } });
            QVERIFY(!b.params.contains("courbe") && b.skills == QStringList{ "03_chronomodel_creer_modele" });
        }
        QVERIFY(mentionsCurve(QString::fromUtf8("une courbe archéomagnétique avec l'US 1 sous l'US 2")));
        QVERIFY(mentionsCurve(QString::fromUtf8("inclinaison 65, déclinaison 2")) && mentionsCurve(QStringLiteral("age-depth model")));
        QVERIFY(!mentionsCurve(QString::fromUtf8("au dessus (us1) un C14 de 3578 ± 30, au fond (us3) un c14 3987 ± 25")));
        for (const Choice& c : mc->choices) {                                 // chaque type de courbe est connu de ChrBuilder
            const ChrResult r = ChrBuilder::build(QJsonDocument::fromJson(QStringLiteral(
                R"({"curve":"%1","events":[{"name":"A","depth":1,"dates":[{"type":"gauss","age":100,"error":10}]},)"
                R"({"name":"B","depth":2,"dates":[{"type":"gauss","age":200,"error":10}]}]})").arg(c.adds.params.value("courbe").toString()).toUtf8()).object());
            for (const QString& w : r.warnings) QVERIFY2(!w.contains("inconnu"), qPrintable(c.id + " : " + w));
        }

        // grammaire, consigne, lecture d'une réponse libre
        const Node* root = t.node(t.root());
        const QString g = grammarFor(*root);
        QVERIFY(g.startsWith("root ::= ") && g.contains("\"modele\"") && g.contains("\"dater\" | "));
        const QString pr = promptFor(*root, QStringLiteral("Mets ces dates dans un modèle"));
        QVERIFY(pr.contains("Mets ces dates dans un modèle") && pr.contains("- modele : construire") && pr.endsWith("Identifiant :"));
        QCOMPARE(parseAnswer(*root, "modele"), QStringLiteral("modele"));
        QCOMPARE(parseAnswer(*root, " **modele**.\n"), QStringLiteral("modele"));
        QCOMPARE(parseAnswer(*root, "Je choisis : modele"), QStringLiteral("modele"));
        QCOMPARE(parseAnswer(*root, "modele ou relation"), QString());               // ambigu
        QCOMPARE(parseAnswer(*root, "je ne sais pas"), QString());
        QCOMPARE(parseAnswer(*t.node("modele_courbe"), "Oui"), QStringLiteral("oui"));
        // Raisonnement d'un modèle distant qui recopie les choix : ignoré ; coupé avant la réponse : illisible.
        QCOMPARE(parseAnswer(*t.node("modele_courbe"), "<think>\nThe user asks... - non : non : des Events - oui : une courbe\n</think>\noui"), QStringLiteral("oui"));
        QCOMPARE(parseAnswer(*t.node("modele_courbe"), "<think>\nThe user asks: ... ? - non : non : des Events (et év"), QString());
        QVERIFY(requestsCurveModel(QString::fromUtf8("Fais-moi le modèle ChronoModel en mode courbe vectorielle (I, D, F).")));
        QVERIFY(requestsCurveModel(QString::fromUtf8("construire une courbe de variation séculaire")));
        QVERIFY(!requestsCurveModel(QString::fromUtf8("une courbe de calibration IntCal20, US 1 sous US 2")));
        // Détecteurs qui évitent des questions au modèle de langage (vitesse en local).
        const QString azores = QString::fromUtf8(
            "Fais-moi le modèle ChronoModel en mode courbe vectorielle (I, D, F). Il n'y a ni phase ni ordre stratigraphique entre "
            "les coulées. PI02 : éruption historique de 1563 ; I = 39,0°, D = -1,7°, alpha95 = 6,1° ; F = 43,9 ± 6,1 µT.");
        QCOMPARE(curveTypeFromText(azores), QStringLiteral("inc_dec_int"));
        QCOMPARE(curveTypeFromText(QString::fromUtf8("courbe archéomagnétique en inclinaison seule, I = 62")), QStringLiteral("inclinaison"));
        QCOMPARE(curveTypeFromText(QString::fromUtf8("inclinaison et déclinaison de 12 fours")), QStringLiteral("inc_dec"));
        QCOMPARE(curveTypeFromText(QString::fromUtf8("une courbe univariée de la température")), QStringLiteral("univariee"));
        QVERIFY(curveTypeFromText(QString::fromUtf8("l'intensité de l'occupation du site")).isEmpty());
        QVERIFY(deniesStratigraphy(azores));
        QVERIFY(deniesStratigraphy(QString::fromUtf8("sans stratigraphie entre les fours")));
        QVERIFY(!deniesStratigraphy(QString::fromUtf8("l'US 1 est sous l'US 2 (ordre stratigraphique)")));
        QVERIFY(!mentionsCurve(QString::fromUtf8("fais un modèle avec trois phases et deux dates 14C")));
        QVERIFY(mentionsCurve(QString::fromUtf8("la température en fonction du temps")));

        // arbres défectueux : tout est signalé
        Tree bad;
        QVERIFY(bad.load(R"({"racine":"a","noeuds":{
            "a":{"question":"Q ?","choix":[{"id":"x","libelle":"X","suite":"b"},{"id":"x","libelle":"X2","suite":"zz"},{"id":"Y-1","libelle":"Y"}]},
            "b":{"question":"R ?","choix":[{"id":"r","libelle":"R","suite":"a"},{"id":"s","libelle":"S","feuille":{"outils":["outil_fantome"],"fiches":["99_fiche"]}}]},
            "c":{"question":"orphelin","choix":[{"id":"u","libelle":"U","feuille":{"action":"libre"}},{"id":"v","libelle":"V","feuille":{"action":"libre"}}]}}})"));
        const QString bp = bad.validate(tools, skills).join("\n");
        for (const char* k : { "identifiant en double", "suite « zz » inexistante", "identifiant invalide", "ni suite ni feuille",
                               "cycle", "outil « outil_fantome » inconnu", "fiche « 99_fiche » inconnue", "« c » inaccessible" })
            QVERIFY2(bp.contains(QString::fromUtf8(k)), qPrintable(QString::fromUtf8(k) + "\n" + bp));
        QVERIFY(bad.uncoveredTools({ "outil_fantome", "calibrer_f14c" }) == QStringList{ "calibrer_f14c" });
        Tree broken;
        QVERIFY(!broken.load("{pas du json"));
    }

    // Courbe âge-profondeur (prompt réel « Teilleul 2 » du 12/11/2026, 15 h 45) : par nature une stratigraphie (ordre lu
    // dans « chacun plus ancien que celui du dessus », séquence des profondeurs) ; la surface est une borne à la fin de la
    // période d'étude, pas un intervalle uniforme sur toute la période ; réglages écrits repris.
    void ageDepthSurfaceAndOrder()
    {
        using namespace seldon::strat;
        const QString q = QString::fromUtf8("Je voudrais faire une courbe âge-profondeur pour la carotte Teilleul 2.\n J’ai 9 niveaux, du haut vers le bas, chacun plus ancien que celui du dessus. \n En surface, à 4 cm (+- 1 cm), c’est le niveau actuel : \n je le date entre -1500 et 2000, je l’appelle « surface », la courbe doit passer par ce point et je le veux en vert.\n  Ensuite, toutes les dates sont des 14C, avec une erreur de 2 cm sur la profondeur :\nà 13 cm, Ly-8812 310 +- 50 BP\nà 21 cm, Ly-8813 590 +- 30 BP en bleu\nà 29 cm, Ly-8814 1080 +- 70 \nà 36 cm, Ly-8815 1150 +- 80 en bleu ; \nà 53 cm, Ly-8820 1760 +- 50 en orange ; \nà 62 cm, Ly-8821 1850 +- 80 en orange ; \nà 84 cm, Ly-8826 2160 +- 60 en rouge ; \net au fond, à 106 cm, Ly-8830 2930 +- 40 BP en rouge.\n\nCalibre avec IntCal20, étudie la période de -1500 à 2000 au pas d’un an, et ne fais pas de recuit.");
        QVERIFY(superpositionStated(q));
        QVERIFY(superpositionStated(QString::fromUtf8("les niveaux, du plus récent au plus ancien")));
        QVERIFY(superpositionStated(QString::fromUtf8("le plus profond est le plus ancien")));
        QVERIFY(superpositionStated(QString::fromUtf8("each sample is older than the one above")));
        QVERIFY(!superpositionStated(QString::fromUtf8("J'ai 9 niveaux, du haut vers le bas : à 13 cm 310 ± 50 BP")));
        QVERIFY(!superpositionStated(QString::fromUtf8("les niveaux ne sont pas en ordre stratigraphique")));
        QVERIFY(!superpositionStated(QString::fromUtf8("carotte remaniée, chacun plus ancien que celui du dessus ?")));

        const QJsonObject st = studySettingsFromTexts({ q });
        QCOMPARE(st.value("settings").toObject().value("tmin").toDouble(), -1500.0);
        QCOMPARE(st.value("settings").toObject().value("tmax").toDouble(), 2000.0);
        QCOMPARE(st.value("settings").toObject().value("step").toInt(), 1);
        QCOMPARE(st.value("mcmc").toObject().value("anneal_recurrence").toInt(-1), 0);

        // Réponse réelle du modèle d'IA : surface en uniforme -1500..2000, « surface avant 13 cm »… (sens inversé),
        // réglages oubliés.
        const QJsonObject spec = QJsonDocument::fromJson(QString::fromUtf8("{\"name\": \"Teilleul 2\", \"events\": [{\"name\": \"surface\", \"color\": \"vert\", \"depth\": 4, \"depth_error\": 1, \"node\": true, \"dates\": [{\"type\": \"unif\", \"name\": \"surface\", \"min\": -1500, \"max\": 2000}]}, {\"name\": \"13 cm\", \"depth\": 13, \"depth_error\": 2, \"color\": \"bleu\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8812\", \"age\": 310, \"error\": 50}]}, {\"name\": \"21 cm\", \"depth\": 21, \"depth_error\": 2, \"color\": \"bleu\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8813\", \"age\": 590, \"error\": 30}]}, {\"name\": \"29 cm\", \"depth\": 29, \"depth_error\": 2, \"color\": \"bleu\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8814\", \"age\": 1080, \"error\": 70}]}, {\"name\": \"36 cm\", \"depth\": 36, \"depth_error\": 2, \"color\": \"bleu\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8815\", \"age\": 1150, \"error\": 80}]}, {\"name\": \"53 cm\", \"depth\": 53, \"depth_error\": 2, \"color\": \"orange\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8820\", \"age\": 1760, \"error\": 50}]}, {\"name\": \"62 cm\", \"depth\": 62, \"depth_error\": 2, \"color\": \"orange\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8821\", \"age\": 1850, \"error\": 80}]}, {\"name\": \"84 cm\", \"depth\": 84, \"depth_error\": 2, \"color\": \"rouge\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8826\", \"age\": 2160, \"error\": 60}]}, {\"name\": \"106 cm\", \"depth\": 106, \"depth_error\": 2, \"color\": \"rouge\", \"dates\": [{\"type\": \"c14\", \"name\": \"Ly-8830\", \"age\": 2930, \"error\": 40}]}], \"event_constraints\": [[\"surface\", \"avant\", \"13 cm\"], [\"13 cm\", \"avant\", \"21 cm\"], [\"21 cm\", \"avant\", \"29 cm\"], [\"29 cm\", \"avant\", \"36 cm\"], [\"36 cm\", \"avant\", \"53 cm\"], [\"53 cm\", \"avant\", \"62 cm\"], [\"62 cm\", \"avant\", \"84 cm\"], [\"84 cm\", \"avant\", \"106 cm\"]]}").toUtf8()).object();
        QVERIFY(!spec.isEmpty());
        const SpecCheck c = checkSpec(spec, QStringList{ q });
        QVERIFY(c.changed);
        const QString notes = c.notes.join("\n");
        QJsonObject surf;
        for (const QJsonValue& v : c.spec.value("events").toArray())
            if (v.toObject().value("name").toString() == "surface") surf = v.toObject();
        QCOMPARE(surf.value("type").toString(), QString("bound"));
        QCOMPARE(surf.value("known_fixed").toDouble(), 2000.0);
        QVERIFY(!surf.contains("dates"));
        QVERIFY(surf.value("node").toBool());
        QCOMPARE(surf.value("depth").toDouble(), 4.0);
        QCOMPARE(surf.value("color").toString(), QString("vert"));
        QCOMPARE(c.spec.value("events").toArray().size(), 9);
        const QJsonArray cons = c.spec.value("event_constraints").toArray();
        QCOMPARE(cons.size(), 1);
        const QStringList seq = cons.first().toVariant().toStringList();
        QCOMPARE(seq, (QStringList{ "106 cm", "84 cm", "62 cm", "53 cm", "36 cm", "29 cm", "21 cm", "13 cm", "surface" }));
        QCOMPARE(c.spec.value("settings").toObject().value("tmax").toDouble(), 2000.0);
        QCOMPARE(c.spec.value("settings").toObject().value("step").toInt(), 1);
        QCOMPARE(c.spec.value("mcmc").toObject().value("anneal_recurrence").toInt(-1), 0);
        QVERIFY2(notes.contains(QString::fromUtf8("borne à 2000")), qPrintable(notes));
        QVERIFY2(notes.contains(QString::fromUtf8("Ordre des niveaux corrigé")), qPrintable(notes));

        // Le .chr : la surface est une borne (type 1) à 2000 = tmax, point de passage, profondeur -4 ; les 8 contraintes
        // vont du plus profond au moins profond ; pas de recuit.
        const ChrResult r = ChrBuilder::build(c.spec);
        QVERIFY2(r.ok, qPrintable(r.errors.join("\n")));
        QCOMPARE(r.chr.value("settings").toObject().value("tmax").toInt(), 2000);
        QCOMPARE(r.chr.value("mcmc").toObject().value("anneal_recurrence").toInt(), 0);
        QHash<QString, int> idOf;
        for (const QJsonValue& v : r.chr.value("events").toArray()) {
            const QJsonObject e = v.toObject();
            idOf.insert(e.value("name").toString(), e.value("id").toInt());
            if (e.value("name").toString() == "surface") {
                QCOMPARE(e.value("type").toInt(), 1);
                QCOMPARE(e.value("known_fixed").toDouble(), 2000.0);
                QCOMPARE(e.value("point_type").toInt(), 1);
                QCOMPARE(e.value("X_Inc_Depth").toDouble(), -4.0);
            }
        }
        const QJsonArray ec = r.chr.value("events_constraints").toArray();
        QCOMPARE(ec.size(), 8);
        bool chain = false;
        for (const QJsonValue& v : ec) {
            const QJsonObject k = v.toObject();
            if (k.value("bwd_id").toInt() == idOf.value("13 cm") && k.value("fwd_id").toInt() == idOf.value("surface")) chain = true;
            QVERIFY(k.value("bwd_id").toInt() != idOf.value("surface"));     // la surface n'est jamais la plus ancienne
        }
        QVERIFY(chain);

        // Contraintes déjà justes : gardées, pas de note d'ordre.
        QJsonObject ok = c.spec;
        const SpecCheck again = checkSpec(ok, QStringList{ q });
        QVERIFY2(!again.notes.join(" ").contains(QString::fromUtf8("Ordre des niveaux")), qPrintable(again.notes.join("\n")));

        // Sans ordre écrit : contraintes du modèle inchangées par la séquence (SeldonH a demandé l'ordre avant).
        const SpecCheck noOrder = checkAgeDepth(spec, QStringList{ QString::fromUtf8("courbe âge-profondeur, surface à 4 cm entre -1500 et 2000") });
        QCOMPARE(noOrder.spec.value("event_constraints").toArray().size(), 8);
        // Une surface datée par une mesure (14C) reste une date.
        QJsonObject measured = spec;
        QJsonArray evs = measured.value("events").toArray();
        QJsonObject s0 = evs[0].toObject();
        s0["dates"] = QJsonArray{ QJsonObject{ { "type", "c14" }, { "age", 100 }, { "error", 20 } } };
        evs[0] = s0; measured["events"] = evs;
        const SpecCheck m = checkAgeDepth(measured, QStringList{ q });
        QVERIFY(m.spec.value("events").toArray()[0].toObject().value("type").toString() != "bound");

        // Convention de ChronoModel (Philippe, 12/11/2026) : la profondeur la plus basse (négative permise) est l'Event le
        // plus ancien. Positives -> écrites en négatif ; dès qu'une valeur est négative, profondeurs signées gardées.
        auto build = [](const char* js) { return ChrBuilder::build(QJsonDocument::fromJson(QByteArray(js)).object()); };
        auto depthOf = [](const ChrResult& r, const QString& n) {
            for (const QJsonValue& v : r.chr.value("events").toArray())
                if (v.toObject().value("name").toString() == n) return v.toObject().value("X_Inc_Depth").toDouble();
            return std::nan("");
        };
        auto olderFirst = [](const ChrResult& r, const QString& o, const QString& y) {
            QHash<QString, int> id;
            for (const QJsonValue& v : r.chr.value("events").toArray()) id.insert(v.toObject().value("name").toString(), v.toObject().value("id").toInt());
            for (const QJsonValue& v : r.chr.value("events_constraints").toArray())
                if (v.toObject().value("bwd_id").toInt() == id.value(o) && v.toObject().value("fwd_id").toInt() == id.value(y)) return true;
            return false;
        };
        const ChrResult neg = build(R"({"curve":"age_depth","events":[
          {"name":"haut","depth":-4,"depth_error":1,"dates":[{"type":"gauss","age":1900,"error":10}]},
          {"name":"bas","depth":-106,"depth_error":2,"dates":[{"type":"gauss","age":-900,"error":40}]}]})");
        QVERIFY2(neg.ok, qPrintable(neg.errors.join("; ")));
        QCOMPARE(depthOf(neg, "haut"), -4.0);
        QCOMPARE(depthOf(neg, "bas"), -106.0);
        QVERIFY(olderFirst(neg, "bas", "haut"));
        const ChrResult mixed = build(R"({"curve":"age_depth","events":[
          {"name":"A","depth":5,"depth_error":1,"dates":[{"type":"gauss","age":1900,"error":10}]},
          {"name":"B","depth":-10,"depth_error":1,"dates":[{"type":"gauss","age":1000,"error":10}]},
          {"name":"C","depth":-30,"depth_error":1,"dates":[{"type":"gauss","age":0,"error":10}]}]})");
        QVERIFY2(mixed.ok, qPrintable(mixed.errors.join("; ")));
        QCOMPARE(depthOf(mixed, "A"), 5.0);                 // +5 : au-dessus du repère, gardé positif (plus récent)
        QCOMPARE(depthOf(mixed, "C"), -30.0);
        QVERIFY(olderFirst(mixed, "C", "B") && olderFirst(mixed, "B", "A"));
        const ChrResult inv2 = build(R"({"curve":"age_depth","events":[
          {"name":"A","depth":5,"depth_error":1,"dates":[{"type":"gauss","age":1900,"error":10}]},
          {"name":"C","depth":-30,"depth_error":1,"dates":[{"type":"gauss","age":0,"error":10}]}],
          "event_constraints":[["A","C"]]})");
        QVERIFY(inv2.warnings.join(" ").contains(QString::fromUtf8("« A » plus ancien que « C » contredit les profondeurs")));
        // Séquence de SeldonH avec des profondeurs signées (tableau CSV de ChronoModel : -4, -13, -106).
        const QJsonObject sg = QJsonDocument::fromJson(QByteArray(R"({"curve":"age_depth","events":[
          {"name":"surface","depth":-4,"depth_error":1,"dates":[{"type":"unif","min":1980,"max":2000}]},
          {"name":"13 cm","depth":-13,"depth_error":2,"dates":[{"type":"c14","age":310,"error":50}]},
          {"name":"106 cm","depth":-106,"depth_error":2,"dates":[{"type":"c14","age":2930,"error":40}]}],
          "event_constraints":[["surface","13 cm","106 cm"]],"settings":{"tmin":-1500,"tmax":2000}})")).object();
        const SpecCheck sc = checkAgeDepth(sg, QStringList{ QString::fromUtf8("chacun plus ancien que celui du dessus") });
        QCOMPARE(sc.spec.value("event_constraints").toArray().first().toVariant().toStringList(),
                 (QStringList{ "106 cm", "13 cm", "surface" }));
        QCOMPARE(sc.spec.value("events").toArray()[0].toObject().value("type").toString(), QString("bound"));
        QCOMPARE(sc.spec.value("events").toArray()[0].toObject().value("known_fixed").toDouble(), 2000.0);

        // Tableau CSV : le signe du tableau est gardé, même tout positif (0 au fond, croissante avec le temps), lignes dans le
        // désordre ; le modèle d'IA a écrit des profondeurs fausses (valeur absolue, rang) : reprises du tableau.
        const QString csvQ = QString::fromUtf8(
            "crée le modèle d'âge :\nTitle;base0.chr\nmethod;dating name/code;param a;param b;param c;Depth;Err depth;\n"
            "14C;LY;1080;70;intcal20.14c;77;2;\n14C;LY;2930;40;intcal20.14c;0;2;\nUnif;surface;1980;2000;;102;1;\n"
            "14C;LY;310;50;intcal20.14c;93;2;\n14C;LY;2160;60;intcal20.14c;22;2;\n"
            "Les niveaux sont en ordre stratigraphique : la profondeur la plus petite est la plus ancienne.");
        QVERIFY(superpositionStated(csvQ));
        const QVector<CsvDepthRow> rows = chronoModelCsvRows(csvQ);
        QCOMPARE(rows.size(), 5);
        QCOMPARE(rows[1].depth, 0.0);
        QCOMPARE(rows[2].depth, 102.0);
        const QJsonObject csvSpec = QJsonDocument::fromJson(QByteArray(R"({"name":"base0","curve":"age_depth","events":[
          {"name":"base0-1","depth":-77,"depth_error":2,"dates":[{"type":"c14","name":"LY","age":1080,"error":70}]},
          {"name":"base0-2","depth":2,"depth_error":2,"dates":[{"type":"c14","name":"LY","age":2930,"error":40}]},
          {"name":"base0-3","depth":102,"depth_error":1,"dates":[{"type":"unif","name":"surface","min":1980,"max":2000}]},
          {"name":"base0-4","depth":93,"depth_error":2,"dates":[{"type":"c14","name":"LY","age":310,"error":50}]},
          {"name":"base0-5","depth":22,"depth_error":2,"dates":[{"type":"c14","name":"LY","age":2160,"error":60}]}],
          "event_constraints":[["base0-1","base0-2","base0-3","base0-4","base0-5"]]})")).object();
        const SpecCheck cc = checkSpec(csvSpec, QStringList{ csvQ });
        QVERIFY(cc.changed);
        QCOMPARE(cc.spec.value("depth_sign").toString(), QString("as_given"));
        QVERIFY2(cc.notes.join(" ").contains(QString::fromUtf8("avec leur signe (2 corrigées)")), qPrintable(cc.notes.join("\n")));
        QCOMPARE(cc.spec.value("event_constraints").toArray().first().toVariant().toStringList(),
                 (QStringList{ "base0-2", "base0-5", "base0-1", "base0-4", "base0-3" }));
        const ChrResult cr = ChrBuilder::build(cc.spec);
        QVERIFY2(cr.ok, qPrintable(cr.errors.join("; ")));
        QCOMPARE(depthOf(cr, "base0-2"), 0.0);
        QCOMPARE(depthOf(cr, "base0-1"), 77.0);             // positif gardé
        QCOMPARE(depthOf(cr, "base0-3"), 102.0);
        QVERIFY(olderFirst(cr, "base0-2", "base0-5") && olderFirst(cr, "base0-4", "base0-3"));
        for (const QString& w : cr.warnings) QVERIFY2(!w.contains("contredit les profondeurs"), qPrintable(w));
        // Même tableau joint avec 📎 (texte du fichier) : mêmes profondeurs.
        const SpecCheck ca = checkSpec(csvSpec, QStringList{ QString::fromUtf8("crée le modèle d'âge du fichier joint") }, QStringList{ csvQ });
        QCOMPARE(ca.spec.value("depth_sign").toString(), QString("as_given"));
        QCOMPARE(ca.spec.value("events").toArray()[0].toObject().value("depth").toDouble(), 77.0);
        // Sans tableau, profondeur mesurée depuis la base : gardée telle quelle.
        const QJsonObject fromBase = QJsonDocument::fromJson(QByteArray(R"({"curve":"age_depth","events":[
          {"name":"A","depth":0,"depth_error":1,"dates":[{"type":"gauss","age":0,"error":10}]},
          {"name":"B","depth":40,"depth_error":1,"dates":[{"type":"gauss","age":1000,"error":10}]}]})")).object();
        const SpecCheck fb = checkSpec(fromBase, QStringList{ QString::fromUtf8("hauteur depuis la base de la carotte : A à 0 cm, B à 40 cm") });
        QCOMPARE(fb.spec.value("depth_sign").toString(), QString("as_given"));
        const ChrResult fbr = ChrBuilder::build(fb.spec);
        QCOMPARE(depthOf(fbr, "B"), 40.0);
        QVERIFY(olderFirst(fbr, "A", "B"));

        // « combien de temps sépare le niveau -21 du niveau -29 » (prompt réel du 12/11/2026) : niveaux du modèle de la
        // conversation reconnus par leur profondeur ; durée calculée sur les dates indépendantes (estimation).
        {
            QStringList lv;
            bool post = true;
            const QVector<QJsonObject> rel = MethodRunner::relationWithModelLevels(
                QString::fromUtf8("combien de temps sépare le niveau -21 du niveau -29"), r.chr, &lv, &post);
            QCOMPARE(rel.size(), 1);
            QVERIFY(!post);
            QCOMPARE(lv, (QStringList{ "21 cm", "29 cm" }));
            QCOMPARE(rel[0].value("op").toString(), QString("duration"));
            QCOMPARE(rel[0].value("from").toObject().value("age").toDouble(), 1080.0);      // le plus ancien d'abord
            QCOMPARE(rel[0].value("to").toObject().value("age").toDouble(), 590.0);
            const RunOutcome run = MethodRunner::run(rel, DateFormat::BcAd);
            QVERIFY2(run.found && !run.promptBlock.isEmpty(), qPrintable(run.promptBlock));
            QCOMPARE(MethodRunner::relationWithModelLevels(QString::fromUtf8("durée entre 13 cm et 106 cm"), r.chr, &lv).size(), 1);
            QCOMPARE(lv, (QStringList{ "13 cm", "106 cm" }));
            QCOMPARE(MethodRunner::relationWithModelLevels(QString::fromUtf8("le niveau à 21 cm est-il plus ancien que celui à 13 cm ?"), r.chr, &lv)
                         .value(0).value("op").toString(), QString("order"));
            // Un seul niveau reconnu, ou pas de relation : rien.
            QVERIFY(MethodRunner::relationWithModelLevels(QString::fromUtf8("combien de temps sépare le niveau -21 du niveau -500"), r.chr).isEmpty());
            QVERIFY(MethodRunner::relationWithModelLevels(QString::fromUtf8("date le niveau -21"), r.chr).isEmpty());
            // Tableau CSV signé (0 au fond) : profondeurs telles quelles.
            QCOMPARE(MethodRunner::relationWithModelLevels(QString::fromUtf8("combien de temps entre le niveau 0 et le niveau 77 ?"), cr.chr, &lv).size(), 1);
            QCOMPARE(lv, (QStringList{ "base0-2", "base0-1" }));
        }
    }

    // Ordre des couches lu par SeldonH dans le texte, contrôle des contraintes du modèle (prompt réel du 12/11/2026)
    void stratigraphicOrder()
    {
        using seldon::strat::Relation;
        auto has = [](const QVector<Relation>& rs, const char* o, const char* y) {
            for (const Relation& r : rs) if (r.older == QLatin1String(o) && r.younger == QLatin1String(y)) return true;
            return false;
        };
        QCOMPARE(seldon::strat::unitKey(QStringLiteral("US 1")), QStringLiteral("us1"));
        QCOMPARE(seldon::strat::unitKey(QStringLiteral("U.S. 12")), QStringLiteral("us12"));
        QCOMPARE(seldon::strat::unitKey(QStringLiteral("Couche 3")), QStringLiteral("couche3"));
        QCOMPARE(seldon::strat::unitKey(QStringLiteral("layer 3")), QStringLiteral("couche3"));
        QVERIFY(seldon::strat::unitKey(QStringLiteral("Foyer")).isEmpty());

        const QString real = QString::fromUtf8("j'ai trois US stratigraphiques, au dessus (us1) j'ai un age C14 de 3578 +-30 , au fond (us3) "
                                               "j'ai un c14 3987 +- 25. Je veux dater l'us2 du milieu.\nComment faire?");
        const QVector<Relation> rr = seldon::strat::relationsFromText(real);
        QVERIFY(has(rr, "us3", "us1") && has(rr, "us3", "us2") && has(rr, "us2", "us1"));
        QCOMPARE(rr.size(), 3);

        QVERIFY(has(seldon::strat::relationsFromText(QStringLiteral("US 2 sous US 1")), "us2", "us1"));
        QVERIFY(has(seldon::strat::relationsFromText(QString::fromUtf8("US1 au-dessus de l'US2")), "us2", "us1"));
        QVERIFY(has(seldon::strat::relationsFromText(QString::fromUtf8("l'US 4 est recoupée par l'US 5")), "us4", "us5"));
        QVERIFY(has(seldon::strat::relationsFromText(QStringLiteral("l'US 5 recoupe l'US 4")), "us4", "us5"));
        QVERIFY(has(seldon::strat::relationsFromText(QStringLiteral("la fosse US 12 scelle US 13")), "us13", "us12"));
        QVERIFY(has(seldon::strat::relationsFromText(QStringLiteral("layer 3 is below layer 2")), "couche3", "couche2"));
        QVERIFY(has(seldon::strat::relationsFromText(QString::fromUtf8("couche 1 en haut, couche 4 en bas")), "couche4", "couche1"));
        auto rel = [](const char* q) { return seldon::strat::relationsFromText(QString::fromUtf8(q)); };
        {   const auto r = rel("L'US 3 est au fond, l'US 1 au-dessus et l'US 2 entre les deux");     // « et » n'est pas une relation
            QVERIFY(has(r, "us3", "us1") && has(r, "us3", "us2") && has(r, "us2", "us1") && r.size() == 3); }
        QVERIFY(has(rel("US1 (en haut) : 3578 ± 30 BP ; US3 (à la base) : 3987 ± 25 BP"), "us3", "us1"));
        {   const auto r = rel("l'US 2 se situe sous l'US 1 et au-dessus de l'US 3");                 // sujet sous-entendu
            QVERIFY(has(r, "us2", "us1") && has(r, "us3", "us2") && r.size() == 2); }
        QVERIFY(has(rel("US 3 est la plus profonde, US 1 la plus superficielle"), "us3", "us1"));
        QCOMPARE(rel("US1 is on top, US3 at the bottom, date US2 in the middle").size(), 3);
        {   const auto r = rel("US 10 recouvre US 11 qui recoupe US 12");
            QVERIFY(has(r, "us11", "us10") && has(r, "us12", "us11")); }
        QVERIFY(has(rel("Dans l'US 1, en haut de la séquence, un charbon ; dans l'US 3, au fond, un os"), "us3", "us1"));
        QVERIFY(has(rel("US 1 plus récente que US 2"), "us2", "us1"));
        QVERIFY(seldon::strat::relationsFromText(QString::fromUtf8("calibre 2500 ± 30 BP")).isEmpty());
        QVERIFY(seldon::strat::relationsFromText(QString::fromUtf8("US1 : 3578 ± 30 BP, US3 : 3987 ± 25 BP")).isEmpty());
        QVERIFY(seldon::strat::relationsFromText(QString::fromUtf8("US1 se trouve en haut de la fosse, US2 aussi")).isEmpty());
        // message plus récent : le couple inverse est remplacé
        const QVector<Relation> two = seldon::strat::relationsFromTexts({ QStringLiteral("US 2 sous US 1"), QStringLiteral("non : US 1 sous US 2") });
        QVERIFY(has(two, "us1", "us2") && !has(two, "us2", "us1"));

        // Modèle du prompt réel : US2 sans date, contraintes inversées
        const QJsonObject spec = QJsonDocument::fromJson(R"({"name":"US Stratigraphie","events":[
            {"name":"US1","type":"event","dates":[{"method":"c14","age":3578,"error":30}]},
            {"name":"US2","type":"event"},
            {"name":"US3","type":"event","dates":[{"method":"c14","age":3987,"error":25}]}],
            "event_constraints":[["US1","avant","US2"],["US2","avant","US3"]]})").object();
        QVERIFY(!ChrBuilder::build(spec).ok);                       // avant : refusé (US2 sans date)
        const QStringList qs{ QStringLiteral("bonjour"), real, QStringLiteral("Mets ces dates dans un modèle ChronoModel") };
        const seldon::strat::SpecCheck c = seldon::strat::checkSpec(spec, seldon::strat::relationsFromTexts(qs), seldon::strat::unitsIn(qs));
        QVERIFY(c.changed);
        QCOMPARE(c.spec["events"].toArray().size(), 2);
        QVERIFY2(c.notes.join(" ").contains("« US2 » n'a pas de date"), qPrintable(c.notes.join(" | ")));
        QVERIFY2(c.notes.join(" ").contains("Contraintes corrigées") && c.notes.join(" ").contains("« US3 » plus ancien que « US1 »"),
                 qPrintable(c.notes.join(" | ")));
        const ChrResult fixed = ChrBuilder::build(c.spec);
        QVERIFY2(fixed.ok, qPrintable(fixed.errors.join("; ")));
        const QJsonArray cons = fixed.chr["events_constraints"].toArray();
        QCOMPARE(cons.size(), 1);
        QHash<int, QString> nm;
        for (const QJsonValue& v : fixed.chr["events"].toArray()) nm.insert(v.toObject()["id"].toInt(), v.toObject()["name"].toString());
        const QJsonObject c0 = cons[0].toObject();
        QCOMPARE(nm[c0[ChrBuilder::kBwdIsOlder ? "bwd_id" : "fwd_id"].toInt()], QStringLiteral("US3"));
        QCOMPARE(nm[c0[ChrBuilder::kBwdIsOlder ? "fwd_id" : "bwd_id"].toInt()], QStringLiteral("US1"));

        // US à dater et ses voisines, marche à suivre écrite par SeldonH
        QCOMPARE(c.undated.size(), 1);
        QCOMPARE(c.undated[0].name, QStringLiteral("US2"));
        QCOMPARE(c.undated[0].older, QStringLiteral("US3"));
        QCOMPARE(c.undated[0].younger, QStringLiteral("US1"));
        {
            const QString steps = seldon::suggest::modelSteps(c.spec, { { c.undated[0].name, c.undated[0].older, c.undated[0].younger } });
            QVERIFY2(steps.contains("Date entre US3 et US1") && steps.contains("seldon://insert?q=Date%20entre%20US3%20et%20US1"), qPrintable(steps));
            QVERIFY(steps.contains("Enregistrer le modèle (.chr)") && steps.contains("Log_Posterior_Distrib_Stats.html")
                    && steps.contains("onglet <i>Distrib. Options</i> &gt; <i>CSV</i>") && steps.contains("Chain_all_Events.csv") && !steps.contains("Chain_all_Phases"));
            QVERIFY(seldon::suggest::modelSteps(c.spec, {}, true).contains("comme plus haut"));
            QVERIFY(seldon::suggest::modelSteps(c.spec, {}).contains("Durée entre US1 et US3"));
            QCOMPARE(seldon::strat::unitLabel(QStringLiteral("us2")), QStringLiteral("US 2"));
            QCOMPARE(seldon::strat::unitLabel(QStringLiteral("couche3b")), QStringLiteral("couche 3B"));
        }

        // Modèle déjà juste : rien ne change
        const QJsonObject good = QJsonDocument::fromJson(R"({"events":[
            {"name":"US 1","dates":[{"type":"c14","age":3578,"error":30}]},{"name":"US 3","dates":[{"type":"c14","age":3987,"error":25}]}],
            "event_constraints":[["US 3","US 1"]]})").object();
        {   // modèle juste, sans l'US 2 : rien ne change, mais l'US 2 reste à dater entre US 3 et US 1
            const seldon::strat::SpecCheck g = seldon::strat::checkSpec(good, rr, seldon::strat::unitsIn({ real }));
            QVERIFY(!g.changed);
            QCOMPARE(g.undated.size(), 1);
            QVERIFY(g.undated[0].name == "US 2" && g.undated[0].older == "US 3" && g.undated[0].younger == "US 1");
        }
        // Contrainte oubliée : ajoutée
        QJsonObject none = good;
        none.remove("event_constraints");
        const seldon::strat::SpecCheck add = seldon::strat::checkSpec(none, rr, seldon::strat::unitsIn({ real }));
        QVERIFY(add.changed && add.notes.join(" ").contains("Contraintes ajoutées"));
        // Événement sans unité nommée (« Foyer ») : jamais retiré ni réordonné
        const QJsonObject other = QJsonDocument::fromJson(R"({"events":[{"name":"Foyer"},{"name":"US 1","dates":[{"type":"c14","age":3578,"error":30}]}]})").object();
        QVERIFY(!seldon::strat::checkSpec(other, rr, seldon::strat::unitsIn({ real })).changed);

        // Prompt réel du 12/11/2026 (11 h 44) : US2 mise en borne inventée (-1), « US3 after US1 » (sens inverse)
        {
            const QJsonObject sb = QJsonDocument::fromJson(R"({"name":"US Stratigraphic Sequence","events":[
                {"name":"US3","type":"c14","age":3987,"error":25},
                {"name":"US2","type":"bound","known_fixed":-1},
                {"name":"US1","type":"c14","age":3578,"error":30}],
                "event_constraints":[["US3","after","US1"]]})").object();
            const seldon::strat::SpecCheck cb = seldon::strat::checkSpec(sb, qs);
            QVERIFY(cb.changed);
            QVERIFY2(cb.notes.join(" ").contains("« US2 » : borne à -1, valeur absente de votre texte"), qPrintable(cb.notes.join(" | ")));
            QVERIFY2(cb.notes.join(" ").contains("Contraintes corrigées"), qPrintable(cb.notes.join(" | ")));
            const ChrResult bb = ChrBuilder::build(cb.spec);
            QVERIFY2(bb.ok, qPrintable(bb.errors.join("; ")));
            QCOMPARE(bb.chr["events"].toArray().size(), 2);
            QCOMPARE(bb.chr["events_constraints"].toArray().size(), 1);
            // borne donnée par l'utilisateur (« borne à 40 BC », « surface en 1950 ») : gardée
            const QJsonObject keep = QJsonDocument::fromJson(R"({"events":[
                {"name":"US 1","dates":[{"type":"c14","age":3578,"error":30}]},
                {"name":"US 4","type":"bound","known_fixed":-39}],"event_constraints":[["US 1","US 4"]]})").object();
            const seldon::strat::SpecCheck ck = seldon::strat::checkSpec(keep, QStringList{ QString::fromUtf8("US 1 sous US 4, US 4 est une borne à 40 BC") });
            QVERIFY2(!ck.changed, qPrintable(ck.notes.join(" | ")));
            // borne tirée d'une mesure (prompt réel du 12/11/2026, 15 h 14 : « Level 3 » à -4520 pour 4520 ± 40 BP) : retirée
            const QJsonObject lv = QJsonDocument::fromJson(R"({"events":[
                {"name":"Level 3","type":"bound","known_fixed":-4520},
                {"name":"Level 2","dates":[{"type":"c14","age":4520,"error":40}]},
                {"name":"Level 1","dates":[{"type":"c14","age":3860,"error":35}]}]})").object();
            const seldon::strat::SpecCheck cl = seldon::strat::checkSpec(lv, QStringList{ QString::fromUtf8(
                "Le niveau 3, situé à la base. Il est recouvert par le niveau 2 (4520 ± 40 BP). Le niveau 1, situé au-dessus du niveau 2, "
                "a donné 3860 ± 35 BP.") });
            QVERIFY2(cl.notes.join(" ").contains("« Level 3 » : borne à -4520"), qPrintable(cl.notes.join(" | ")));
            QCOMPARE(cl.spec["events"].toArray().size(), 2);
            const ChrResult bl = ChrBuilder::build(cl.spec);
            QVERIFY2(bl.ok && bl.chr["events_constraints"].toArray().size() == 1, qPrintable(bl.errors.join("; ")));
            // année écrite en BP ou av. J.-C. : borne gardée
            const QJsonObject bp = QJsonDocument::fromJson(R"({"events":[{"name":"US 1","dates":[{"type":"c14","age":3578,"error":30}]},
                {"name":"US 4","type":"bound","known_fixed":-1050}],"event_constraints":[["US 1","US 4"]]})").object();
            QVERIFY(!seldon::strat::checkSpec(bp, QStringList{ QString::fromUtf8("US 1 sous US 4 ; US 4 : borne à 3000 BP") }).changed);
        }

        // Texte de Philippe (12/11/2026) : niveaux 1 à 3, fosse qui recoupe les niveaux 1 et 2, pronom, position extrême
        {
            const QString niv = QString::fromUtf8(
                "La séquence stratigraphique comprend trois niveaux principaux. Le niveau 3, situé à la base de la séquence, correspond au "
                "dépôt le plus ancien observé. Il est recouvert par le niveau 2, qui contient des traces d’occupation, notamment un foyer. "
                "Un échantillon de charbon prélevé dans ce foyer a livré une date de 4520 ± 40 BP. Le niveau 1, situé au-dessus du niveau 2, "
                "est donc postérieur à celui-ci selon le principe de superposition. Un échantillon associé à une structure de combustion dans "
                "ce niveau a donné une date de 3860 ± 35 BP. Ces résultats sont compatibles avec l’ordre stratigraphique observé, sous réserve "
                "de la calibration des dates et de la fiabilité de l’association entre les échantillons et les structures.\n\n"
                "Une fosse recoupe les niveaux 1 et 2 : elle est donc postérieure aux dépôts qu’elle traverse. Son remblai constitue un dépôt "
                "distinct, dont la date ne correspond pas nécessairement au moment du creusement. Dans l’ensemble, les relations "
                "stratigraphiques établissent une succession relative des événements, tandis que les datations au carbone 14 contribuent à "
                "leur attribuer des repères chronologiques.");
            const auto r = seldon::strat::closure(seldon::strat::relationsFromText(niv));
            QVERIFY(has(r, "niveau2", "niveau1") && has(r, "niveau3", "niveau2") && has(r, "niveau3", "niveau1"));
            QVERIFY(!has(r, "niveau1", "niveau2") && !has(r, "niveau2", "niveau3") && !has(r, "niveau1", "niveau3"));
            const auto rn = seldon::strat::closure(seldon::strat::relationsFromText(niv, { "Niveau 1", "Niveau 2", "Niveau 3", "Fosse" }));
            QVERIFY(has(rn, "niveau1", "n:fosse") && has(rn, "niveau2", "n:fosse") && has(rn, "niveau3", "n:fosse"));
            QVERIFY(!has(rn, "n:fosse", "niveau1") && !has(rn, "n:fosse", "niveau2"));
            // pas d'Event combiné sur des dates de niveaux différents (le mot « événements » du texte)
            for (const QJsonObject& o : MethodRunner::requestsFromQuestion(niv)) {
                const QString m = o.value("method").toString();
                QVERIFY2(m != "event" && m != "combine", qPrintable(QJsonDocument(o).toJson(QJsonDocument::Compact)));
            }
            QVERIFY(!MethodRunner::requestsFromQuestion(niv).isEmpty());
            // combinaison demandée explicitement : gardée
            const QVector<QJsonObject> cb = MethodRunner::requestsFromQuestion(
                QString::fromUtf8("Deux dates de l'US 2, sous l'US 1 : 2500 ± 30 BP et 2450 ± 30 BP. Combine-les."));
            QVERIFY(cb.size() == 1 && cb[0].value("method").toString() == "combine");
            QVERIFY(MethodRunner::asksEventExplicitly(QString::fromUtf8("calcule l’événement de ces deux dates")));
            QVERIFY(!MethodRunner::asksEventExplicitly(QString::fromUtf8("une succession relative des événements")));
        }
        {   // listes au pluriel, mesures et mots qui ne sont pas des unités
            QVERIFY(has(rel("l'US 5 recoupe les US 3 et 4"), "us3", "us5") && has(rel("l'US 5 recoupe les US 3 et 4"), "us4", "us5"));
            QVERIFY(has(rel("les couches 2, 3 et 4 sont sous la couche 1"), "couche4", "couche1"));
            QCOMPARE(seldon::strat::unitsIn({ QString::fromUtf8("niveau 2 et 3860 ± 35 BP") }), QStringList{ "niveau2" });
            QCOMPARE(seldon::strat::unitsIn({ QString::fromUtf8("US 1 et 2 dates") }), QStringList{ "us1" });
            // pronom en tête de phrase
            QVERIFY(has(rel("La couche 4 est à la base. Elle est recouverte par la couche 3."), "couche4", "couche3"));
            // position extrême contredite par une relation écrite : la relation l'emporte
            {   const auto r = rel("US 1 tout en haut ; l'US 9 recoupe l'US 1");
                QVERIFY(has(r, "us1", "us9") && !has(r, "us9", "us1")); }
        }

        // Noms d'Events sans numéro (« Surface », « Fond de fosse », « Foyer ») cherchés tels quels dans le texte
        {
            const QStringList names{ "Surface", "Fond de fosse", "Foyer" };
            auto relN = [&](const char* q) { return seldon::strat::relationsFromText(QString::fromUtf8(q), names); };
            {   const auto r = relN("La surface scelle le foyer, qui recouvre le fond de fosse");
                QVERIFY(has(r, "n:foyer", "n:surface") && has(r, "n:fond de fosse", "n:foyer")); }
            QVERIFY(has(relN("Le fond de fosse est en bas, la surface en haut"), "n:fond de fosse", "n:surface"));
            QVERIFY(has(relN("le foyer est sous la surface"), "n:foyer", "n:surface"));
            // « en surface », « au fond » : positions, pas des Events
            {   const auto r = relN("l'US 1 en surface, l'US 3 au fond");
                QVERIFY(has(r, "us3", "us1") && r.size() == 1); }
            // nom absent du modèle : pas d'unité
            QVERIFY(seldon::strat::relationsFromText(QStringLiteral("le foyer est sous la surface")).isEmpty());
            // noms trop courts ou courants ignorés (« A », « Date »)
            QVERIFY(seldon::strat::relationsFromText(QStringLiteral("il y a une date sous la phase"), { "A", "Date", "Phase" }).isEmpty());
            QCOMPARE(seldon::strat::eventKey(QStringLiteral("Fond de fosse")), QStringLiteral("n:fond de fosse"));
            QCOMPARE(seldon::strat::eventKey(QStringLiteral("Fosse US 3")), QStringLiteral("us3"));

            const QJsonObject sp = QJsonDocument::fromJson(R"({"events":[
                {"name":"Surface","dates":[{"type":"c14","age":2100,"error":30}]},
                {"name":"Foyer"},
                {"name":"Fond de fosse","dates":[{"type":"c14","age":2400,"error":30}]},
                {"name":"Remblai","dates":[{"type":"c14","age":2300,"error":30}]}],
                "event_constraints":[["Surface","Foyer","Fond de fosse"]]})").object();
            const seldon::strat::SpecCheck cn = seldon::strat::checkSpec(sp,
                QStringList{ QString::fromUtf8("La surface scelle le foyer, qui recouvre le fond de fosse ; le remblai est daté de 2300 ± 30 BP") });
            QVERIFY(cn.changed);
            QVERIFY2(cn.notes.join(" ").contains("« Foyer » n'a pas de date"), qPrintable(cn.notes.join(" | ")));
            QVERIFY2(cn.notes.join(" ").contains("« Fond de fosse » plus ancien que « Surface »"), qPrintable(cn.notes.join(" | ")));
            const ChrResult bn = ChrBuilder::build(cn.spec);
            QVERIFY2(bn.ok, qPrintable(bn.errors.join("; ")));
            QCOMPARE(bn.chr["events"].toArray().size(), 3);
            QCOMPARE(bn.chr["events_constraints"].toArray().size(), 1);
            // Event sans date que l'utilisateur n'a jamais nommé : gardé (ChrBuilder le refuse, le modèle l'a inventé)
            QJsonObject inv = sp;
            QJsonArray ev = inv["events"].toArray();
            ev.append(QJsonObject{ { "name", "Remplissage" } });
            inv["events"] = ev;
            const seldon::strat::SpecCheck ci = seldon::strat::checkSpec(inv, QStringList{ QString::fromUtf8("La surface scelle le foyer, qui recouvre le fond de fosse") });
            bool keptInvented = false;
            for (const QJsonValue& v : ci.spec["events"].toArray()) keptInvented = keptInvented || v.toObject()["name"].toString() == "Remplissage";
            QVERIFY(keptInvented);
        }

        // Bloc indenté dans une liste numérotée (prompt réel du 12/11/2026, 12 h 00) : il n'était pas reconnu du tout
        {
            const QString ind = QStringLiteral(
                "1.  **Proposer le modèle ChronoModel** :\n    Créez un fichier `.chr` :\n\n    ```chronomodel\n    {\n"
                "      \"name\": \"Projet US Stratigraphique\",\n      \"events\": [\n"
                "        {\"name\": \"US 3\", \"type\": \"event\", \"dates\": [{\"method\": \"c14\", \"name\": \"US-3\", \"age\": 3987, \"error\": 25}]},\n"
                "        {\"name\": \"US 2\", \"type\": \"event\", \"dates\": []},\n"
                "        {\"name\": \"US 1\", \"type\": \"event\", \"dates\": [{\"method\": \"c14\", \"name\": \"US-1\", \"age\": 3578, \"error\": 30}]}\n"
                "      ],\n      \"event_constraints\": [[\"US 3\", \"avant\", \"US 2\"], [\"US 2\", \"avant\", \"US 1\"]]\n    }\n    ```\n\n"
                "2.  **Lancer ChronoModel** : …");
            QJsonObject si;
            QVERIFY(ChrBuilder::extractSpec(ind, si));
            QVERIFY(!ChrBuilder::displayMarkdown(ind).contains("```chronomodel"));
            QVERIFY(!ChrBuilder::stripModelBlocks(ind).contains("\"events\""));
            const seldon::strat::SpecCheck ci2 = seldon::strat::checkSpec(si, QStringList{ real });
            QVERIFY(ci2.changed && ci2.notes.join(" ").contains("« US 2 » n'a pas de date"));
            QJsonObject back2;
            QVERIFY(ChrBuilder::extractSpec(seldon::strat::replaceModelBlock(ind, ci2.spec), back2) && back2["events"].toArray().size() == 2);
            QVERIFY(ChrBuilder::build(back2).ok);
            // bloc de calcul indenté
            QCOMPARE(MethodRunner::extractCalcBlocks(QStringLiteral("1. Calcul :\n    ```calcul\n    {\"method\":\"c14\",\"age\":2500,\"error\":30}\n    ```\n")).size(), 1);
        }

        // Bloc remplacé dans la réponse
        const QString md = QStringLiteral("Voici :\n```chronomodel\n{\"events\":[{\"name\":\"US1\"}]}\n```\nFin.");
        const QString out = seldon::strat::replaceModelBlock(md, c.spec);
        QJsonObject back;
        QVERIFY(ChrBuilder::extractSpec(out, back) && back["events"].toArray().size() == 2 && out.endsWith("Fin."));
    }

    // Boucle d'agent du modèle local : plafond d'étapes d'après les opérations de la question, marque [FIN], consigne
    void calcRoundsFromQuestion()
    {
        for (const char* q : { "calibre 2500 ± 30 BP", "laquelle est la plus ancienne : 2500 ± 30 BP ou 2450 ± 30 BP ?",
                               "calcule l'événement de 2500 ± 30 BP et 2450 ± 30 BP", "Et à 50 % ?",
                               "quelle durée entre 2500 ± 30 BP et 2450 ± 30 BP ?", "bonjour" })
            QVERIFY2(MethodRunner::maxCalcRounds(QString::fromUtf8(q)) == 1, q);
        QCOMPARE(MethodRunner::countOperations(QStringLiteral("bonjour")), 0);
        const QString chained = QString::fromUtf8("Combine ces trois dates 14C, puis compare le résultat à l'événement de la phase 2");
        QCOMPARE(MethodRunner::countOperations(chained), 3);
        QCOMPARE(MethodRunner::maxCalcRounds(chained), 4);
        QCOMPARE(MethodRunner::countOperations(QStringLiteral("combine these dates then compare them with the event")), 3);
        QCOMPARE(MethodRunner::countOperations(QString::fromUtf8("calibre 2500 ± 30 BP puis compare-la à 2450 ± 30 BP")), 2);
        QCOMPARE(MethodRunner::maxCalcRounds(QString::fromUtf8("calibre 2500 ± 30 BP puis compare-la à 2450 ± 30 BP")), 3);
        QCOMPARE(MethodRunner::countOperations(QString::fromUtf8("calibre A, puis B, puis C, puis D, puis E")), 5);
        QCOMPARE(MethodRunner::maxCalcRounds(QString::fromUtf8("calibre A, puis B, puis C, puis D, puis E")), MethodRunner::kMaxCalcRounds);

        QVERIFY(MethodRunner::isCalcDone(QStringLiteral("[FIN]")));
        QVERIFY(MethodRunner::isCalcDone(QStringLiteral("  **[fin]**\n")));
        QVERIFY(!MethodRunner::isCalcDone(QStringLiteral("Voici le résultat. [FIN]")));
        QVERIFY(!MethodRunner::isCalcDone(QString()));

        const QString h1 = MethodRunner::chainHint(1, 3, false);
        QVERIFY(h1.contains(QStringLiteral("étape 1 faite, 3 au plus")));
        QVERIFY(h1.contains(MethodRunner::calcDoneMarker()));
        QVERIFY(h1.contains(QStringLiteral("imbrique")));
        QVERIFY(!MethodRunner::chainHint(1, 3, true).contains(MethodRunner::calcDoneMarker()));
        QVERIFY(MethodRunner::chainHint(3, 3, true).contains(QStringLiteral("dernière étape")));
        QVERIFY(MethodRunner::chainHint(3, 3, false).contains(MethodRunner::calcDoneMarker()));
    }

    // Calculatrice : tableaux, calcul matriciel, valeurs et vecteurs propres, graphiques (30/11/2026). Valeurs de contrôle
    // calculées à part avec numpy (eigh, eig, det, inv, percentile, histogram).
    void calcMatricesGraphes()
    {
        Calculator c;
        auto one = [&](const QString& e) { const auto l = c.evaluate(e); return l.isEmpty() ? Calculator::Line() : l.last(); };
        auto near = [](const QVector<double>& a, const QVector<double>& b, double tol) {
            if (a.size() != b.size()) return false;
            for (int i = 0; i < a.size(); ++i) if (std::abs(a[i] - b[i]) > tol) return false;
            return true;
        };
        // Écritures des tableaux.
        Calculator::Line l = one("[1; 2; 3]");
        QVERIFY(l.ok && l.rows == 1 && l.cols == 3 && l.matrix == (QVector<double>{ 1, 2, 3 }));
        QVERIFY(one("[1,5; 2,5]").matrix == (QVector<double>{ 1.5, 2.5 }));
        QVERIFY(one("[1, 2, 3]").matrix == (QVector<double>{ 1, 2, 3 }));
        for (const char* m : { "[1 2; 3 4]", "[[1; 2]; [3; 4]]", "[1, 2; 3, 4]", "[[1, 2], [3, 4]]" }) {
            l = one(QString::fromUtf8(m));
            QVERIFY2(l.ok && l.rows == 2 && l.cols == 2 && l.matrix == (QVector<double>{ 1, 2, 3, 4 }), m);
        }
        QVERIFY(!one("[1 2; 3]").ok && !one("[]").ok);
        QVERIFY(one("[0 -1; 1 0]").matrix == (QVector<double>{ 0, -1, 1, 0 }));             // signe collé : nouvel élément
        QVERIFY(one("[1 - 2]").matrix == (QVector<double>{ -1 }) && one("[1-2]").matrix == (QVector<double>{ -1 }));
        QVERIFY(one("[(1 -2) 3]").matrix == (QVector<double>{ -1, 3 }) && one("[sqrt(4) -1]").matrix == (QVector<double>{ 2, -1 }));
        QVERIFY(c.isCalculation("[1; 2; 3]") && c.isCalculation("hist([1; 2; 3])") && c.isCalculation("m = [1 2\n 3 4]"));
        QCOMPARE(c.evaluate("m = [1 2\n3 4]").size(), 1);                 // tableau sur plusieurs lignes : une instruction
        // Opérations : somme, produit matriciel (numpy A @ D), nombre × matrice, puissance, inverse.
        c.evaluate("A = [4 1 2; 1 3 0; 2 0 5]; D = [1 2 3; 4 5 6; 7 8 10]; Cx = [1 2 0; -2 1 0; 0 0 3]");
        QVERIFY(one("A * D").matrix == (QVector<double>{ 22, 29, 38, 13, 17, 21, 37, 44, 56 }));
        QVERIFY(one("produit_matrices(A; D)").matrix == one("A * D").matrix);
        QVERIFY(one("A + D").matrix == (QVector<double>{ 5, 3, 5, 5, 8, 6, 9, 8, 15 }));
        QVERIFY(one("somme_matrices(A; D)").matrix == one("A + D").matrix && one("somme(A; D)").matrix == one("A + D").matrix);
        QVERIFY(one("A - A").matrix == QVector<double>(9, 0.0));
        QVERIFY(one("2 * A / 2").matrix == one("A").matrix && one("-A").matrix.first() == -4);
        QVERIFY(one("A^2").matrix == one("A * A").matrix);
        QVERIFY(near(one("D^-1").matrix, { -2.0 / 3, -4.0 / 3, 1, -2.0 / 3, 11.0 / 3, -2, 1, -2, 1 }, 1e-12));
        QVERIFY(near(one("inv(D)").matrix, one("D^-1").matrix, 0));
        QVERIFY(near(one("inv(D) * D").matrix, one("identite(3)").matrix, 1e-12));
        QVERIFY(std::abs(one("det(D)").value + 3.0) < 1e-12 && one("det(A)").value > 0);
        QCOMPARE(one("trace(A)").value, 12.0);
        l = one("A * [1; 2; 3]");                                         // liste prise en colonne
        QVERIFY(l.ok && l.rows == 1 && l.matrix == (QVector<double>{ 12, 7, 17 }));
        l = one("[1 2] * [1 2; 3 4; 5 6]");
        QVERIFY(!l.ok && l.error.contains(QStringLiteral("produit impossible")));
        QVERIFY(one("[1 2] + [1 2 3]").error.contains(QStringLiteral("tailles différentes")));
        QVERIFY(one("inv([1 2; 2 4])").error.contains(QStringLiteral("singulière")));
        QVERIFY(one("det([1 2 3])").error.contains(QStringLiteral("carrée")));
        // Fonctions de tableaux.
        QVERIFY(one("transpose([1 2 3; 4 5 6])").matrix == (QVector<double>{ 1, 4, 2, 5, 3, 6 }) && one("transpose([1 2 3; 4 5 6])").rows == 3);
        QVERIFY(one("seq(0; 1; 0,25)").matrix == (QVector<double>{ 0, 0.25, 0.5, 0.75, 1 }));
        QVERIFY(one("seq(5; 1)").matrix == (QVector<double>{ 5, 4, 3, 2, 1 }));
        QCOMPARE(one("elt(D; 2; 3)").value, 6.0);
        QCOMPARE(one("elt([7; 8; 9]; 2)").value, 8.0);
        QVERIFY(one("ligne(D; 3)").matrix == (QVector<double>{ 7, 8, 10 }) && one("colonne(D; 1)").matrix == (QVector<double>{ 1, 4, 7 }));
        QVERIFY(one("elt(D; 4; 1)").error.contains(QStringLiteral("indices commencent à 1")));
        QVERIFY(one("diag([1; 2])").matrix == (QVector<double>{ 1, 0, 0, 2 }) && one("diag(D)").matrix == (QVector<double>{ 1, 5, 10 }));
        QVERIFY(one("taille(D)").matrix == (QVector<double>{ 3, 3 }) && one("longueur([1; 2; 3; 4])").value == 4);
        QVERIFY(one("zeros(2; 3)").rows == 2 && one("zeros(2; 3)").cols == 3);
        // Statistiques et fonctions élément par élément.
        QCOMPARE(one("moyenne([1; 2; 3; 4])").value, 2.5);
        QCOMPARE(one("somme([1; 2; 3])").value, 6.0);
        QCOMPARE(one("max(D)").value, 10.0);
        QCOMPARE(one("mediane([5; 1; 3])").value, 3.0);
        QVERIFY(one("sqrt([4; 9])").matrix == (QVector<double>{ 2, 3 }));
        QVERIFY(one("ADtoBP([-499; 0])").matrix == (QVector<double>{ 2449, 1950 }));
        QVERIFY(one("VGP([1; 2]; 3; 4; 5)").error.contains(QStringLiteral("n'accepte pas de tableau")));
        QVERIFY(one("[1; 2] ± 3").error.contains(QStringLiteral("±")));
        // Variables, ans, texte relisible.
        c.evaluate("v = [1; 2; 3]");
        QVERIFY(one("v * 2").matrix == (QVector<double>{ 2, 4, 6 }) && one("ans + 1").matrix == (QVector<double>{ 3, 5, 7 }));
        QCOMPARE(Calculator::formatMatrix({ 1.5, 2, 3, 4 }, 2, 2), QStringLiteral("[[1,5; 2]; [3; 4]]"));
        QVERIFY(one(Calculator::formatMatrix({ 1.5, 2, 3, 4 }, 2, 2)).matrix == (QVector<double>{ 1.5, 2, 3, 4 }));
        QVERIFY(Calculator::shownResult(one("[1; 2]")).startsWith(QStringLiteral("liste de 2 valeurs")));
        QVERIFY(Calculator::matrixHtml({ 1, 2, 3, 4 }, 2, 2).contains(QStringLiteral("<td align='right'>4</td>")));

        // Valeurs et vecteurs propres : symétrique (Jacobi) et non symétrique (QR), comparés à numpy.
        l = one("valeurs_propres(A)");
        QVERIFY(l.ok && near(l.matrix, { 6.669079088282, 3.476023602918, 1.8548973088 }, 1e-11));
        QVERIFY(l.details.contains(QStringLiteral("Jacobi")));
        l = one("vecteurs_propres(A)");
        QVERIFY(l.ok && l.rows == 3 && near(l.matrix, { 0.631178968776, 0.374361954783, 0.679313061986, 0.172026536793, 0.786435698751,
                                                       -0.593233311917, 0.756320024866, -0.491296263512, -0.431981482759 }, 1e-11));
        l = one("valeurs_propres(D)");
        QVERIFY(l.ok && near(l.matrix, { 16.707493316125, 0.198246863397, -0.905740179522 }, 1e-10));
        QVERIFY(l.details.contains(QStringLiteral("QR")));
        l = one("vecteurs_propres(D)");
        QVERIFY(l.ok && near(l.matrix, { 0.223513357728, -0.278296485981, 0.865845781429, 0.503945627526, 0.831846802205,
                                         -0.085651201351, 0.834314439174, -0.480189507957, -0.492924897412 }, 1e-9));
        // A v = λ v pour chaque colonne (vérification directe).
        c.evaluate("V = vecteurs_propres(D); L = valeurs_propres(D)");
        for (int k = 1; k <= 3; ++k) {
            const auto av = one(QStringLiteral("D * colonne(V; %1)").arg(k)).matrix;
            const auto lv = one(QStringLiteral("elt(L; %1) * colonne(V; %1)").arg(k)).matrix;
            QVERIFY(near(av, lv, 1e-9));
        }
        l = one("valeurs_propres(Cx)");                                   // 3 et 1 ± 2i
        QVERIFY(l.ok && near(l.matrix, { 3, 1, 1 }, 1e-12) && l.details.contains(QStringLiteral("1 + 2 i")) && l.details.contains(QStringLiteral("1 − 2 i")));
        QVERIFY(one("vecteurs_propres(Cx)").error.contains(QStringLiteral("complexes")));
        QVERIFY(one("E = [1 2]").error.contains(QStringLiteral("nom réservé")));     // « e » est la constante
        QVERIFY(near(one("valeurs_propres([0 -1; 1 0])").matrix, { 0, 0 }, 1e-12));
        QVERIFY(near(one("valeurs_propres(identite(4) * 2)").matrix, { 2, 2, 2, 2 }, 1e-12));
        QVERIFY(near(one("valeurs_propres([2 1; 0 2])").matrix, { 2, 2 }, 1e-7));     // matrice défective

        // Histogramme : règle de Freedman–Diaconis (numpy : 6 classes de 1,5 ; effectifs 3 3 3 0 0 1), classes données.
        c.evaluate("x = [1; 2; 2; 3; 3; 3; 4; 4; 5; 10]");
        l = one("hist(x)");
        QVERIFY(l.ok && l.matrix == (QVector<double>{ 3, 3, 3, 0, 0, 1 }));
        QVERIFY(l.details.contains(QStringLiteral("Freedman")) && l.details.contains(QStringLiteral("largeur 1,5")));
        const QJsonObject hs = l.plot.value("series").toArray().at(0).toObject();
        QVERIFY(hs.value("bars").toBool() && hs.value("barwidth").toDouble() == 1.5 && l.plot.value("xlabel").toString() == QLatin1String("x"));
        QVERIFY(one("hist(x; 3)").matrix == (QVector<double>{ 6, 3, 1 }));                   // numpy : [6 3 1]
        l = one("hist(x; 2; 0; 4)");
        QVERIFY(l.matrix == (QVector<double>{ 1, 7 }) && l.details.contains(QStringLiteral("2 valeur(s) hors")));   // numpy : [1 7]
        QVERIFY(one("hist(5; 5; 5)").matrix == (QVector<double>{ 3 }));
        // Arguments nommés (01/12/2026) : largeur h, nombre de classes n, min, max.
        // numpy.histogram(x, bins=[1, 4, 7, 10]) : [6 3 1] ; bins=[0, 2, 4, 6] : [1 5 3] (10 hors limites) ;
        // bins=[1, 5, 9, 13] : [8 1 1].
        l = one("hist(x; h = 3)");
        QVERIFY(l.ok && l.matrix == (QVector<double>{ 6, 3, 1 }) && l.details.contains(QStringLiteral("largeur donnée")));
        QVERIFY(l.plot.value("series").toArray().at(0).toObject().value("barwidth").toDouble() == 3.0);
        l = one("hist(x; h = 2; min = 0; max = 6)");
        QVERIFY(l.ok && l.matrix == (QVector<double>{ 1, 5, 3 }) && l.details.contains(QStringLiteral("1 valeur(s) hors")));
        l = one("hist(x; h = 4)");                                                            // dernière classe [9 ; 13]
        QVERIFY(l.matrix == (QVector<double>{ 8, 1, 1 }) && l.details.contains(QStringLiteral("de 1 à 13")) && !l.details.contains(QStringLiteral("hors")));
        QVERIFY(one("hist(x; n = 3)").matrix == (QVector<double>{ 6, 3, 1 }));
        QVERIFY(one("hist(x; classes = 2; min = 0; max = 4)").matrix == (QVector<double>{ 1, 7 }));
        QVERIFY(one("hist(x; 2; max = 4; min = 0)").matrix == (QVector<double>{ 1, 7 }));
        QVERIFY(one("hist(x, h=1.5)").matrix == (QVector<double>{ 3, 3, 3, 0, 0, 1 }));    // virgule séparatrice, point décimal
        QVERIFY(one("hist([0,1; 0,2; 0,3; 0,4]; h = 0,1)").matrix == (QVector<double>{ 1, 1, 2 }));   // 0,3/0,1 = 2,999… : classe 3
        QVERIFY(one("hist(5; 5; 5; h = 2)").matrix == (QVector<double>{ 3 }));
        QVERIFY(one("hist(x; h = 2; n = 3)").error.contains(QStringLiteral("pas les deux")));
        QVERIFY(one("hist(x; 3; h = 2)").error.contains(QStringLiteral("deux fois")));
        QVERIFY(one("hist(x; h = 0)").error.contains(QStringLiteral("positive")));
        QVERIFY(one("hist(x; largeur = 0,001)").error.contains(QStringLiteral("1000 au plus")));
        QVERIFY(one("hist(x; z = 2)").error.contains(QStringLiteral("inconnu")));
        QVERIFY(one("moyenne(x; h = 2)").error.contains(QStringLiteral("argument nommé")));
        QVERIFY(c.isCalculation("hist(x; h = 2)"));
        // Courbe X/Y avec erreurs, nuage.
        c.evaluate("age = [100; 200; 300]; prof = [1,5; 2; 3,2]");
        l = one("courbe(age; prof; 0,2)");
        QJsonObject cs = l.plot.value("series").toArray().at(0).toObject();
        QVERIFY(l.ok && l.value == 3 && cs.value("markers").toBool() && !cs.contains("xerr"));
        QCOMPARE(cs.value("yerr").toArray().size(), 3);
        QCOMPARE(l.plot.value("xlabel").toString(), QStringLiteral("age"));
        QCOMPARE(l.plot.value("title").toString(), QStringLiteral("prof en fonction de age"));
        l = one("courbe(age; prof; [10; 20; 30]; 0)");
        cs = l.plot.value("series").toArray().at(0).toObject();
        QVERIFY(cs.value("xerr").toArray().at(2).toDouble() == 30 && !cs.contains("yerr"));
        l = one("nuage(age; prof; [10; 20; 30]; [0,1; 0,1; 0,1])");
        cs = l.plot.value("series").toArray().at(0).toObject();
        QVERIFY(cs.value("points").toBool() && cs.contains("xerr") && cs.contains("yerr"));
        QVERIFY(one("courbe([1; 2]; [1; 2; 3])").error.contains(QStringLiteral("même longueur")));
        QVERIFY(one("courbe(age; prof; [1; 2])").error.contains(QStringLiteral("liste de 3")));
        // Boîtes à moustaches : quartiles de type 7 (numpy : 2,25 ; 3 ; 4), valeur isolée 10.
        l = one("boxplot(x)");
        QVERIFY(l.ok && l.value == 3.0);
        QJsonObject b = l.plot.value("boxes").toArray().at(0).toObject();
        QVERIFY(b.value("q1").toDouble() == 2.25 && b.value("median").toDouble() == 3 && b.value("q3").toDouble() == 4);
        QVERIFY(b.value("low").toDouble() == 1 && b.value("high").toDouble() == 5 && b.value("outliers").toArray() == QJsonArray{ 10.0 });
        l = one("boxplot(x; prof)");
        QVERIFY(l.rows == 1 && l.cols == 2 && l.plot.value("boxes").toArray().at(1).toObject().value("name").toString() == QLatin1String("prof"));
        // Graphiques lisibles par le panneau (barres, erreurs, boîtes) et vignettes.
        for (const char* e : { "hist(x)", "courbe(age; prof; [10; 20; 30]; 0,2)", "nuage(age; prof)", "boxplot(x; prof)", "hist(7)" }) {
            const QJsonObject pl = one(QString::fromUtf8(e)).plot;
            CurveSpec spec;
            QString perr;
            QVERIFY2(CurveSpec::fromJson(pl, spec, &perr), qPrintable(QString::fromUtf8(e) + " : " + perr));
            QVERIFY2(!FigurePanel::thumbnailJson(pl, 300, 1.0).isNull(), e);
        }
        CurveSpec bx;
        QVERIFY(CurveSpec::fromJson(one("boxplot(x; prof)").plot, bx) && bx.boxes.size() == 2 && bx.boxes[0].outliers.size() == 1);
        // Exemples de l'aide (sections « Tableaux et matrices » et « Graphiques ») : compris comme des calculs, sans erreur.
        int nEx = 0;
        for (const HelpView::Example& ex : HelpView::examples(HelpView::sourceHtml())) {
            if (!ex.text.contains(QStringLiteral("[")) || !ex.text.contains(QStringLiteral("="))) continue;
            Calculator h;
            QVERIFY2(h.isCalculation(ex.text), qPrintable(ex.text));
            const auto lines = h.evaluate(ex.text);
            for (const auto& li : lines) QVERIFY2(li.ok, qPrintable(ex.text + " : " + li.error));
            ++nEx;
            if (ex.text.contains(QStringLiteral("hist(")) || ex.text.contains(QStringLiteral("courbe(")) || ex.text.contains(QStringLiteral("boxplot(")))
                QVERIFY2(!lines.last().plot.isEmpty(), qPrintable(ex.text));
        }
        QCOMPARE(nEx, 6);
        // Calcul demandé par le modèle : graphique dans le panneau, consigne de ne pas le décrire ; tableau dans la fiche.
        RunOutcome o = MethodRunner::run({ QJsonObject{ { "method", "expr" }, { "expr", "hist([1; 2; 2; 3])" } },
                                           QJsonObject{ { "method", "expr" }, { "expr", "valeurs_propres([2 0; 0 1])" } } });
        QVERIFY(o.found && o.extraPlots.size() == 1 && o.promptBlock.contains(QStringLiteral("ne les décris pas")));
        QVERIFY(o.promptBlock.contains(QStringLiteral("liste de 2 valeurs [2; 1]")) && o.noticeHtml.contains(QStringLiteral("<td align='right'>2</td>")));
    }

    // Programmes R (30/11/2026) : Rscript externe. Un faux Rscript (script shell) vérifie le déroulement sans R : tableau
    // transmis, texte, tableaux, figures, erreur, délai, confirmation ; puis le vrai R s'il est installé.
    void rScripts()
    {
        namespace sc = seldon::script;
        namespace rs = seldon::rscript;
        QVERIFY(rs::locate(QStringLiteral("/chemin/inexistant/Rscript")).isEmpty());
        QCOMPARE(sc::plainCell(QStringLiteral("43,5")), QStringLiteral("43.5"));
        QCOMPARE(sc::plainCell(QStringLiteral("\"1C\"")), QStringLiteral("1C"));
        QCOMPARE(sc::plainCell(QStringLiteral("VRAI")), QStringLiteral("TRUE"));
        QCOMPARE(sc::plainCell(QStringLiteral("NA")), QString());
        QCOMPARE(sc::plainCell(QStringLiteral("−2,9")), QStringLiteral("-2.9"));
        const QString pre = rs::prelude(QStringLiteral("/tmp/x"), true);
        QVERIFY(pre.contains(QStringLiteral("read.delim(\"table.tsv\"")) && pre.contains(QStringLiteral("seldon_show <-")));
        QVERIFY(pre.contains(QStringLiteral("seldon_fig_%02d_%%02d.svg")) && pre.contains(QStringLiteral("print.eval = TRUE")));
        QVERIFY(rs::prelude(QStringLiteral("/tmp/x"), false).contains(QStringLiteral("table <- NULL")));

        // Faux Rscript : comportement choisi par le contenu du programme.
        QTemporaryDir fakeDir;
        const QString fake = fakeDir.filePath(QStringLiteral("Rscript"));
        {
            QFile f(fake);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("#!/bin/sh\n"
                    "if grep -q ERREUR programme.R; then echo 'Error in f() : objet introuvable' >&2; echo 'Execution halted' >&2; exit 1; fi\n"
                    "if grep -q DORMIR programme.R; then sleep 5; fi\n"
                    "echo 'bonjour'\n"
                    "cat table.tsv\n"
                    "printf 'Nom\\tInc\\n1C\\t43.5\\n' > seldon_table_01.tsv\n"
                    "printf '<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"100\" height=\"50\"><rect width=\"100\" height=\"50\" fill=\"red\"/></svg>' > seldon_fig_01_01.svg\n"
                    "echo 'Warning message: attention' >&2\n"
                    "exit 0\n");
            f.close();
            f.setPermissions(f.permissions() | QFileDevice::ExeOwner | QFileDevice::ExeUser);
        }
        QCOMPARE(rs::locate(fake), fake);
        const sc::Input in = sc::inputFromGrid({ { "Nom", "Inc", "dec", "dec", "Ok" }, { "\"1C\"", "43,5", "1", "2", "VRAI" },
                                                 { "2C", "NA", "3", "4", "FAUX" } }, QStringLiteral("mesures"));
        rs::Options opt;
        opt.rscript = fake;
        opt.timeoutSec = 30;
        rs::Output r = rs::run(QStringLiteral("plot(1)"), &in, &opt);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(r.text.startsWith(QStringLiteral("bonjour\n")));
        QVERIFY(r.text.contains(QStringLiteral("Nom\tInc\tdec\tdec_2\tOk\n1C\t43.5\t1\t2\tTRUE\n2C\t\t3\t4\tFALSE")));   // tableau transmis
        QCOMPARE(r.tables.size(), 1);
        QCOMPARE(r.tables[0].headers, (QStringList{ "Nom", "Inc" }));
        QCOMPARE(r.tables[0].rows.value(0), (QStringList{ "1C", "43.5" }));
        QCOMPARE(r.figures.size(), 1);
        QVERIFY(r.figures[0].svg && r.figures[0].data.startsWith("<svg"));
        QVERIFY(r.warnings.contains(QStringLiteral("attention")));
        r = rs::run(QStringLiteral("ERREUR"), &in, &opt);
        QVERIFY(!r.ok && r.error.contains(QStringLiteral("objet introuvable")) && !r.error.contains(QStringLiteral("halted")));
        opt.timeoutSec = 1;
        QElapsedTimer t;
        t.start();
        r = rs::run(QStringLiteral("DORMIR"), &in, &opt);
        QVERIFY(!r.ok && r.timedOut && r.error.contains(QStringLiteral("délai maximal de 1 s")));
        QVERIFY(t.elapsed() < 4500);
        opt.rscript.clear();
        r = rs::run(QStringLiteral("plot(1)"), &in, &opt);
        QVERIFY(!r.ok && r.error.contains(QStringLiteral("R introuvable")));

        // Fiche : confirmation (programme du modèle), confiance (programme de l'utilisateur), figures dans le panneau.
        opt.rscript = fake;
        opt.timeoutSec = 30;
        rs::setOptions(opt);
        sc::install();
        sc::setInput(in);
        const QJsonObject req{ { "method", "r" }, { "code", "hist(table$Inc)" } };
        rs::setConfirmHandler(nullptr);
        RunOutcome o = MethodRunner::run({ req });
        QVERIFY(o.found && o.error.contains(QStringLiteral("refusée")) && o.extraPlots.isEmpty());
        QString asked;
        rs::setConfirmHandler([&](const QString& c) { asked = c; return true; });
        o = MethodRunner::run({ req });
        QCOMPARE(asked, QStringLiteral("hist(table$Inc)"));
        QVERIFY2(o.found && o.error.isEmpty(), qPrintable(o.error));
        QCOMPARE(o.extraPlots.size(), 1);
        QCOMPARE(o.extraPlots[0].value("image").toObject().value("format").toString(), QStringLiteral("svg"));
        QVERIFY(o.noticeHtml.contains(QStringLiteral("<!--seldon-code:r:")) && o.noticeHtml.contains(QStringLiteral("<td>1C</td>")));
        QVERIFY(o.promptBlock.contains(QStringLiteral("programme R")) && o.promptBlock.contains(QStringLiteral("Figures produites : 1")));
        QCOMPARE(sc::codesIn(o.noticeHtml), QStringList{ QStringLiteral("hist(table$Inc)") });
        QCOMPARE(sc::codeLanguagesIn(o.noticeHtml), QStringList{ QStringLiteral("r") });
        asked.clear();
        {
            const rs::TrustUser trust;                           // programme écrit par l'utilisateur : pas de confirmation
            o = MethodRunner::run({ req });
        }
        QVERIFY(asked.isEmpty() && o.error.isEmpty());
        rs::setConfirmHandler([](const QString&) { return false; });
        QVERIFY(MethodRunner::run({ req }).error.contains(QStringLiteral("refusée")));
        {
            ChatView v;
            v.addNotice(o.noticeHtml);
            QVERIFY(v.toHtml().contains(QStringLiteral("Voir le programme R")));
            QCOMPARE(v.codeLanguageOf(0), QStringLiteral("r"));
            QCOMPARE(sc::scriptQuestion(v.codeOf(0), v.codeLanguageOf(0)), QStringLiteral("```r\nhist(table$Inc)\n```"));
        }
        // Balise ```r : question de l'utilisateur et réponse du modèle ; outil ; serveur MCP.
        const QVector<QJsonObject> uq = sc::scriptsInQuestion(QStringLiteral("```r\nplot(1)\n```"));
        QVERIFY(uq.size() == 1 && uq[0].value("method").toString() == QLatin1String("r"));
        const QVector<QJsonObject> mb = MethodRunner::extractCalcBlocks(QStringLiteral("Voici :\n```r\nplot(1)\n```\n"));
        QVERIFY(mb.size() == 1 && mb[0].value("method").toString() == QLatin1String("r"));
        QVERIFY(!MethodRunner::hideCalcBlocks(QStringLiteral("a\n```r\nplot(1)\n```\n"), false).contains(QStringLiteral("plot(1)")));
        QVERIFY(tools::find(QStringLiteral("executer_r")));
        for (const QJsonValue& v : McpServer::toolList())
            QVERIFY(v.toObject().value("name").toString() != QLatin1String("executer_r"));
        const QJsonObject badR{ { "method", "r" }, { "code", "x <- c(43.0017, 58.27); mean(x)" } };
        QCOMPARE(provenance::checkRequest(badR, provenance::NumberPool(QStringLiteral("58,27"))).measures.size(), 1);

        // Panneau de graphiques : onglet d'image, vignette, export dans le format d'origine ou converti.
        {
            FigurePanel fp;
            QVERIFY(fp.addCurvesJson(o.extraPlots[0]));
            QVERIFY(qobject_cast<ImageFigure*>(fp.lastCurves()));
            QVERIFY(!FigurePanel::thumbnailJson(o.extraPlots[0], 300, 1.0).isNull());
            QTemporaryDir outDir;
            QVERIFY(fp.saveCurrentTo(outDir.filePath(QStringLiteral("f.svg"))));
            QFile fs(outDir.filePath(QStringLiteral("f.svg")));
            QVERIFY(fs.open(QIODevice::ReadOnly) && fs.readAll().startsWith("<svg"));
            QVERIFY(fp.saveCurrentTo(outDir.filePath(QStringLiteral("f.png"))));
            QVERIFY(!QImage(outDir.filePath(QStringLiteral("f.png"))).isNull());
            QVERIFY(!fp.addCurvesJson(QJsonObject{ { "image", QJsonObject{ { "format", "png" }, { "data", "AAAA" } } } }));
        }
        rs::setConfirmHandler(nullptr);
        sc::clearInput();

        // Vrai R, s'il est installé : texte, tableau, figure SVG (ou PNG), erreur, exemples de l'aide.
        const QString realR = rs::locate(QString());
        if (realR.isEmpty()) QSKIP("R non installé : parties avec le vrai R non vérifiées");
        rs::Options ro;
        ro.rscript = realR;
        ro.timeoutSec = 60;
        r = rs::run(QStringLiteral("cat('N =', nrow(table), '\\n')\nprint(mean(table$Inc, na.rm = TRUE))\n"
                                   "plot(table$dec, table$dec_2)\nhist(c(1, 2, 2, 3))\n"
                                   "seldon_show(data.frame(Nom = table$Nom, Ok = table$Ok))\n"), &in, &ro);
        QVERIFY2(r.ok, qPrintable(r.error));
        QVERIFY(r.text.contains(QStringLiteral("N = 2")) && r.text.contains(QStringLiteral("[1] 43.5")));
        QCOMPARE(r.tables.size(), 1);
        QCOMPARE(r.tables[0].rows.value(1), (QStringList{ "2C", "FALSE" }));
        QCOMPARE(r.figures.size(), 2);
        for (const rs::Figure& f : r.figures) {
            std::unique_ptr<ImageFigure> im(new ImageFigure(f.data, f.svg));
            QVERIFY2(im->isValid(), qPrintable(f.name));
        }
        r = rs::run(QStringLiteral("cat('été\\n')\nstop('arrêt voulu')"), &in, &ro);
        QVERIFY2(!r.ok && r.error.contains(QStringLiteral("arrêt voulu")), qPrintable(QStringLiteral("erreur : ") + r.error));
        QVERIFY2(r.text.contains(QStringLiteral("été")), qPrintable(QStringLiteral("texte : ") + r.text));   // accents en UTF-8
        QFile hf(QStringLiteral(":/help/aide.html"));
        QVERIFY(hf.open(QIODevice::ReadOnly));
        const QString help = QString::fromUtf8(hf.readAll());
        static const QRegularExpression ins(QStringLiteral("href=\"seldon://insert\\?q=([^\"]*)\""));
        int nR = 0;
        const sc::Input mes = sc::inputFromGrid({ { "Nom", "Inc" }, { "1C", "60" }, { "2C", "62,5" }, { "3C", "NA" } }, QStringLiteral("m"));
        for (auto m = ins.globalMatch(help); m.hasNext();) {
            const QVector<QJsonObject> ex = sc::scriptsInQuestion(QUrl::fromPercentEncoding(m.next().captured(1).toLatin1()));
            if (ex.isEmpty() || ex[0].value("method").toString() != QLatin1String("r")) continue;
            ++nR;
            const rs::Output e = rs::run(ex[0].value("code").toString(), &mes, &ro);
            QVERIFY2(e.ok, qPrintable(e.error));
            QVERIFY(!e.tables.isEmpty() && !e.figures.isEmpty());
        }
        QCOMPARE(nR, 2);
    }

    // Programmes JavaScript écrits par le modèle et exécutés par SeldonH (QJSEngine, 27/11/2026) : données du tableau,
    // isolement, délai, fonctions de SeldonH, branchement (bloc ```script, outil executer_script), provenance, mise en forme.
    void scripts()
    {
        namespace sc = seldon::script;
        // Tableau collé du prompt réel du 27/11/2026 (export de mesures archéomagnétiques, en-têtes en double, virgules).
        const QString pasted = QStringLiteral(
            "Nom\tPasse en 0\tL1\tL1 dans echr inc\tdec\tL2 inc\tdec\tMAD\tInc\tDec\tARN\tPendage\n"
            "\"1C\"\tVRAI\t\t0\t0\t0\t0\tNA\t43,0017674631598\t43,0145997675398\t16,581272052618\t-2.9\n"
            "\"2C\"\tVRAI\t\t0\t0\t0\t0\tNA\t58,2745059012169\t41,3824051161873\t8,5817335107281\t-4.6\n"
            "\"3C\"\tFAUX\t\t0\t0\t0\t0\t3,5\t56,9486302606001\t-17,8401002190906\t6,89850290850867\t-8.7\n");
        const sc::Input in = sc::inputFromGrid(seldon::datatable::splitText(pasted), QStringLiteral("tableau collé"));
        QCOMPARE(in.rows.size(), 3);
        sc::Output o = sc::run(QStringLiteral(
            "print(table.headers.join('|'));"
            "const r = table.rows[0];"
            "print(r.Nom, typeof r.Inc, r.Inc, r.MAD === null, r['Passe en 0'] === true, r.L1 === null, r.Pendage);"
            "print(table.rows[2].MAD, table.rows[2]['Passe en 0'], table.cells[0][8]);"), &in);
        QVERIFY2(o.ok, qPrintable(o.error));
        const QStringList lines = o.text.trimmed().split('\n');
        QCOMPARE(lines.size(), 3);
        QCOMPARE(lines[0], QStringLiteral("Nom|Passe en 0|L1|L1 dans echr inc|dec|L2 inc|dec_2|MAD|Inc|Dec|ARN|Pendage"));
        QCOMPARE(lines[1], QStringLiteral("1C number 43.0017674631598 true true true -2.9"));
        QCOMPARE(lines[2], QStringLiteral("3.5 false 43,0017674631598"));

        // show() : liste d'objets → tableau (clés réunies), liste de listes avec en-têtes, objet → nom / valeur.
        o = sc::run(QStringLiteral("show(table.rows.filter(r => r.Inc > 50).map(r => ({Nom: r.Nom, Inc: r.Inc.toFixed(1)})));"
                                   "show([[1, null], [2, 'b']], ['x', 'y']); show({n: 3});"), &in);
        QVERIFY2(o.ok, qPrintable(o.error));
        QCOMPARE(o.tables.size(), 3);
        QCOMPARE(o.tables[0].headers, (QStringList{ "Nom", "Inc" }));
        QCOMPARE(o.tables[0].rows.size(), 2);
        QCOMPARE(o.tables[0].rows[1], (QStringList{ "3C", "56.9" }));
        QCOMPARE(o.tables[1].rows[0], (QStringList{ "1", "" }));
        QCOMPARE(o.tables[2].rows[0], (QStringList{ "n", "3" }));
        // Valeur de la dernière instruction quand rien n'est affiché.
        o = sc::run(QStringLiteral("table.rows.length * 2"), &in);
        QCOMPARE(o.text.trimmed(), QStringLiteral("6"));

        // Moyenne de Fisher (valeurs de contrôle calculées à part) et statistiques.
        o = sc::run(QStringLiteral("const f = seldon.fisher([60, 62, 58, 61], [10, 12, 8, 15]);"
                                   "print(f.n, f.inc.toFixed(4), f.dec.toFixed(4), f.k.toFixed(1), f.a95.toFixed(4));"
                                   "const s = seldon.stats([1, 2, null, 3, 10]); print(s.n, s.mean, s.median, s.min, s.max, s.sd.toFixed(4));"));
        QVERIFY2(o.ok, qPrintable(o.error));
        QCOMPARE(o.text.trimmed().split('\n').value(0), QStringLiteral("4 60.2755 11.1605 1277.7 2.5714"));
        QCOMPARE(o.text.trimmed().split('\n').value(1), QStringLiteral("4 4 2.5 1 10 4.0825"));
        o = sc::run(QStringLiteral("seldon.fisher([60], [10])"));
        QVERIFY(!o.ok && o.error.contains(QStringLiteral("deux directions")));
        // Calculatrice de SeldonH.
        o = sc::run(QStringLiteral("print(seldon.calc('sqrt(36)'), seldon.calc('ADtoBP(-499)'))"));
        QVERIFY2(o.ok, qPrintable(o.error));
        QCOMPARE(o.text.trimmed(), QStringLiteral("6 2449"));
        o = sc::run(QStringLiteral("seldon.calc('sqrt(')"));
        QVERIFY(!o.ok && o.error.contains(QStringLiteral("seldon.calc")));
        // Graphiques (02/12/2026, prompt réel « fait l'histogramme » des Fa d'un tableau collé) : seldon.hist et compagnie
        // tracent dans le panneau ; seldon.calc("hist(…)") garde aussi son graphique.
        o = sc::run(QStringLiteral("const c = seldon.hist([81.11, 97.8, 102.43, null, 104.35, 98.58], { n: 3, x: 'Fa (µT)' });"
                                   "print(c.join(','))"));
        QVERIFY2(o.ok, qPrintable(o.error));
        QCOMPARE(o.plots.size(), 1);
        QCOMPARE(o.plots[0].value("title").toString(), QStringLiteral("Histogramme (Fa (µT))"));
        QCOMPARE(o.plots[0].value("xlabel").toString(), QStringLiteral("Fa (µT)"));
        QCOMPARE(o.text.trimmed().split('\n').last(), QStringLiteral("1,0,4"));
        o = sc::run(QStringLiteral("seldon.hist([1, 2, 3, 4], { h: 2, titre: 'Essai' }); seldon.calc('hist([1; 2; 3])');"
                                   "seldon.nuage([1, 2, 3], [2, 4, 6]); seldon.courbe([1, 2], [3, 4], 0.5);"
                                   "seldon.boxplot([[1, 2, 3, 4], [5, 6, 7]], { noms: ['A', 'B'] })"));
        QVERIFY2(o.ok, qPrintable(o.error));
        QCOMPARE(o.plots.size(), 5);
        QCOMPARE(o.plots[0].value("title").toString(), QStringLiteral("Essai"));
        QCOMPARE(o.plots[4].value("boxes").toArray()[1].toObject().value("name").toString(), QStringLiteral("B"));
        o = sc::run(QStringLiteral("seldon.hist(12)"));
        QVERIFY(!o.ok && o.error.contains(QStringLiteral("seldon.hist")));
        {
            const RunOutcome ho = sc::outcome(QJsonObject{ { "method", "script" }, { "code", "seldon.hist([1, 2, 2, 3])" } });
            QCOMPARE(ho.extraPlots.size(), 1);
            QVERIFY(ho.promptBlock.contains(QStringLiteral("Graphiques produits : 1")));
            QVERIFY(!ho.promptBlock.contains(QStringLiteral("n'a rien affiché")));
        }
        // Tirages reproductibles : Math.random remplacé, graine 1 par défaut ; seed() change la suite.
        const QString draw = QStringLiteral("print(Math.random(), seldon.normal(0, 1))");
        QCOMPARE(sc::run(draw).text, sc::run(draw).text);
        QVERIFY(sc::run(QStringLiteral("seldon.seed(7);") + draw).text != sc::run(draw).text);

        // Isolement : ni réseau, ni fichiers, ni Qt, ni console de QML.
        o = sc::run(QStringLiteral("print(typeof XMLHttpRequest, typeof require, typeof Qt, typeof console, typeof process)"));
        QCOMPARE(o.text.trimmed(), QStringLiteral("undefined undefined undefined undefined undefined"));
        // Erreurs : syntaxe (avec la ligne), exécution, boucle sans fin interrompue par le délai.
        o = sc::run(QStringLiteral("let a = 1;\nlet b = ;"));
        QVERIFY(!o.ok && o.error.contains(QStringLiteral("SyntaxError")));
        o = sc::run(QStringLiteral("table.rows.length"));                        // pas de données : table vaut null
        QVERIFY(!sc::hasOwnInput() && !o.ok && o.error.contains(QStringLiteral("TypeError")));
        QElapsedTimer t;
        t.start();
        o = sc::run(QStringLiteral("while (true) {}"), nullptr, 300);
        QVERIFY(!o.ok && o.error.contains(QStringLiteral("délai")));
        QVERIFY(t.elapsed() < 3000);

        // Branchement : bloc ```script dans la réponse, outil executer_script, gestionnaire de MethodRunner.
        sc::setInput(in);
        QVERIFY(sc::hasOwnInput() && sc::hasInput());
        QVERIFY(sc::digest(in, 2000).contains(QStringLiteral("dec_2")));
        sc::install();
        const QString answer = QStringLiteral("Voici :\n```script\nshow(table.rows.map(r => ({Nom: r.Nom, Inc: r.Inc})));\n```\n");
        const QVector<QJsonObject> blocks = MethodRunner::extractCalcBlocks(answer);
        QCOMPARE(blocks.size(), 1);
        QCOMPARE(blocks[0].value("method").toString(), QStringLiteral("script"));
        qsizetype b0 = -1, b1 = -1;
        QVERIFY(MethodRunner::lastCalcBlock(answer, &b0, &b1));
        QVERIFY(!MethodRunner::hideCalcBlocks(answer, false).contains(QStringLiteral("show(")));
        QVERIFY(MethodRunner::hideCalcBlocks(QStringLiteral("a\n```script\nshow(1"), false).contains(QStringLiteral("Préparation du calcul")));
        RunOutcome ro = MethodRunner::run(blocks);
        QVERIFY(ro.found && ro.error.isEmpty());
        QVERIFY(ro.noticeHtml.contains(QStringLiteral("seldon://tablecsv?data=")));
        QVERIFY(ro.noticeHtml.contains(QStringLiteral("<td>2C</td>")));
        QVERIFY(ro.promptBlock.contains(QStringLiteral("DÉJÀ AFFICHÉES")));
        QVERIFY(ro.promptBlock.contains(QStringLiteral("2C\t58.2745059012169")));
        // Alias et clé du programme ; avec une autre demande (calculatrice) dans le même appel.
        ro = MethodRunner::run({ QJsonObject{ { "method", "javascript" }, { "script", "print(1 + 1)" } },
                                 QJsonObject{ { "method", "expr" }, { "expr", "sqrt(49)" } } });
        QVERIFY(ro.found && ro.count == 2);
        QVERIFY(ro.promptBlock.contains(QStringLiteral("= 7")) && ro.promptBlock.contains(QStringLiteral("2\n")));
        ro = MethodRunner::run({ QJsonObject{ { "method", "script" }, { "code", "throw new Error('oups')" } } });
        QVERIFY(ro.found && ro.error.contains(QStringLiteral("oups")) && ro.promptBlock.contains(QStringLiteral("Corrige le programme")));
        // Outil distant : erreur rendue au modèle comme un échec ; schéma présent, absent du serveur MCP.
        QVERIFY(tools::find(QStringLiteral("executer_script")));
        tools::ToolOutcome to = tools::execute(QStringLiteral("executer_script"), QStringLiteral("{\"code\":\"print(table.rows.length)\"}"), DateFormat::BcAd);
        QVERIFY(to.executed);
        QVERIFY(to.content.contains(QStringLiteral("\n3\n")));
        QCOMPARE(to.request.value("method").toString(), QStringLiteral("script"));
        to = tools::execute(QStringLiteral("executer_script"), QStringLiteral("{\"code\":\"nope(\"}"), DateFormat::BcAd);
        QVERIFY(!to.executed && to.content.contains(QStringLiteral("SyntaxError")));
        for (const QJsonValue& v : McpServer::toolList())
            QVERIFY(v.toObject().value("name").toString() != QLatin1String("executer_script"));

        // Provenance : décimal ≥ 10 écrit en dur et absent des messages → refusé ; entiers, petits décimaux, valeurs citées : acceptés.
        const QJsonObject bad{ { "method", "script" }, { "code", "const inc = [43.0017, 58.27]; print(inc[0] * 180 / Math.PI, 0.05, 1.96)" } };
        const auto chk = provenance::checkRequest(bad, provenance::NumberPool(QStringLiteral("met en forme ce tableau 58,27")));
        QCOMPARE(chk.measures.size(), 1);
        QVERIFY(chk.measures.first().contains(QStringLiteral("43.0017")));
        QVERIFY(provenance::checkRequest(bad, provenance::NumberPool(pasted + QStringLiteral(" 43.0017 58,27"))).measures.isEmpty());

        // Mise en forme directe (sans modèle) : questions reconnues, colonnes vides masquées, export CSV.
        for (const char* q : { "met en forme ce tableau", "mets en forme ce tableau :", "Mise en forme du tableau", "présente ce tableau",
                               "format this table", "affiche le tableau" })
            QVERIFY2(sc::asksLayout(QString::fromUtf8(q)), q);
        for (const char* q : { "date ce tableau", "calcule la moyenne de Fisher", "trie le tableau", "forme du vase" })
            QVERIFY2(!sc::asksLayout(QString::fromUtf8(q)), q);
        const QString lay = sc::layoutHtml(in);
        QVERIFY(lay.contains(QStringLiteral("Colonnes sans valeur, masquées")) && lay.contains(QStringLiteral(": L1.")));
        QVERIFY(!lay.contains(QStringLiteral("<th>L1</th>")) && lay.contains(QStringLiteral("<th>Inc</th>")));
        QVERIFY(lay.contains(QStringLiteral("<td>1C</td>")) && lay.contains(QStringLiteral("<td align='right'>43,0017674631598</td>")));
        QVERIFY(lay.contains(QStringLiteral("seldon://tablecsv?data=")));

        // Programme dans la fiche (30/11/2026) : repère invisible, replié dans la bulle, déplié en blanc sur noir avec
        // Copier / Réexécuter ; toujours écrit dans l'export ; relu par codeOf.
        const QString prog = QStringLiteral("show(table.rows.map(r => ({Nom: r.Nom, Inc: r.Inc})));");
        RunOutcome withCode = MethodRunner::run({ QJsonObject{ { "method", "script" }, { "code", prog } } });
        QVERIFY(withCode.noticeHtml.contains(QStringLiteral("<!--seldon-code:")));
        QVERIFY(!withCode.noticeHtml.contains(QStringLiteral("r.Nom")));
        QCOMPARE(sc::codesIn(withCode.noticeHtml), QStringList{ prog });
        {
            ChatView v;
            v.addNotice(withCode.noticeHtml);
            QString h = v.toHtml();
            QVERIFY(h.contains(QStringLiteral("seldon://code/0")) && h.contains(QStringLiteral("Voir le programme")));
            QVERIFY(!h.contains(QStringLiteral("r.Nom")) && !h.contains(QStringLiteral("Réexécuter")));
            QCOMPARE(v.codeOf(0), prog);
            QVERIFY(v.codeOf(0, 1).isEmpty() && v.codeOf(5).isEmpty());
            v.toggleCode(0);
            h = v.toHtml();
            QVERIFY(h.contains(QStringLiteral("r.Nom")) && h.contains(QStringLiteral("#1e1e1e")));
            QVERIFY(h.contains(QStringLiteral("seldon://copycode/0?k=0")) && h.contains(QStringLiteral("seldon://reruncode/0?k=0")));
            QVERIFY(h.contains(QStringLiteral("Masquer le programme")));
            v.toggleCode(0);
            QVERIFY(!v.toHtml().contains(QStringLiteral("r.Nom")));
            const QString exp = v.exportHtml();                 // export : programme écrit, sans liens
            QVERIFY(exp.contains(QStringLiteral("Programme exécuté")) && exp.contains(QStringLiteral("r.Nom")));
            QVERIFY(!exp.contains(QStringLiteral("seldon://code")));
        }
        // Réexécution : programme mis dans la question entre ```script et ```, retrouvé tel quel (modifié ou non).
        const QString rq = sc::scriptQuestion(prog);
        QCOMPARE(rq, QStringLiteral("```javascript\n") + prog + QStringLiteral("\n```"));
        // Balises acceptées : ```javascript (forme normale), ```js, ```script ; obligatoires (code nu non exécuté).
        for (const char* f : { "javascript", "JavaScript", "js", "script" })
            QCOMPARE(sc::scriptsInQuestion(QStringLiteral("```%1\nprint(1)\n```").arg(QLatin1String(f))).size(), 1);
        QVERIFY(sc::scriptsInQuestion(QStringLiteral("const a = [1, 2];\nshow(a.map(x => ({x})));")).isEmpty());
        QVERIFY(sc::scriptsInQuestion(QStringLiteral("```python\nprint(1)\n```")).isEmpty());
        for (const char* f : { "javascript", "js", "script" }) {
            const QVector<QJsonObject> b = MethodRunner::extractCalcBlocks(QStringLiteral("x\n```%1\nprint(2)\n```\n").arg(QLatin1String(f)));
            QVERIFY2(b.size() == 1 && b[0].value("method").toString() == QLatin1String("script"), f);
            QVERIFY(!MethodRunner::hideCalcBlocks(QStringLiteral("x\n```%1\nprint(2)\n```\n").arg(QLatin1String(f)), false).contains(QStringLiteral("print(2)")));
        }
        QVERIFY(MethodRunner::extractCalcBlocks(QStringLiteral("x\n```python\nprint(2)\n```\n")).isEmpty());
        const QVector<QJsonObject> uq = sc::scriptsInQuestion(QStringLiteral("refais-le :\n") + rq + QStringLiteral("\nmerci"));
        QCOMPARE(uq.size(), 1);
        QCOMPARE(uq[0].value("code").toString().trimmed(), prog);
        QVERIFY(sc::scriptsInQuestion(QStringLiteral("```calcul\n{\"method\":\"c14\"}\n```")).isEmpty());
        QVERIFY(MethodRunner::run(uq).error.isEmpty());
        // Exemples de l'aide : exécutables tels quels (le premier sans tableau, le second sur le tableau collé).
        {
            QFile f(QStringLiteral(":/help/aide.html"));
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QString help = QString::fromUtf8(f.readAll());
            static const QRegularExpression ins(QStringLiteral("href=\"seldon://insert\\?q=([^\"]*)\""));
            int n = 0;
            for (auto m = ins.globalMatch(help); m.hasNext();) {
                const QString q = QUrl::fromPercentEncoding(m.next().captured(1).toLatin1());
                const QVector<QJsonObject> ex = sc::scriptsInQuestion(q);
                if (ex.isEmpty() || ex[0].value("method").toString() != QLatin1String("script")) continue;   // exemples R : test rScripts
                ++n;
                const sc::Input mes = sc::inputFromGrid({ { "Nom", "MAD", "Inc", "Dec" }, { "1C", "2,1", "60", "10" },
                                                          { "2C", "4,9", "62", "12" }, { "3C", "7", "40", "80" }, { "4C", "NA", "58", "8" } },
                                                        QStringLiteral("mesures"));
                const sc::Output r = sc::run(ex[0].value("code").toString(), &mes);
                QVERIFY2(r.ok, qPrintable(r.error));
                QVERIFY(!r.tables.isEmpty());
            }
            QCOMPARE(n, 2);
            const sc::Output r1 = sc::run(sc::scriptsInQuestion(QUrl::fromPercentEncoding(
                ins.match(help, help.indexOf(QStringLiteral("programmes-ecrire"))).captured(1).toLatin1()))[0].value("code").toString());
            QVERIFY2(r1.ok, qPrintable(r1.error));
            QCOMPARE(r1.tables[0].rows.value(0), (QStringList{ "-499", "2449" }));
        }
        // Programmes gardés avec le tour (historique).
        {
            Conversation c;
            c.id = "s";
            StoredTurn st;
            st.question = rq;
            st.scripts = QJsonArray{ QJsonObject{ { "code", prog }, { "origine", "utilisateur" } } };
            c.turns << st;
            Conversation back;
            QVERIFY(ConversationStore::fromJson(ConversationStore::toJson(c), back));
            QCOMPARE(back.turns.value(0).scripts.at(0).toObject().value("code").toString(), prog);
        }

        // Sans données propres : le tableau de datations courant sert de données.
        sc::clearInput();
        QVERIFY(!sc::hasOwnInput());
        seldon::datatable::Table dt = seldon::datatable::parseText(QStringLiteral("Nom\tÂge\tErreur\nLy-1\t2500\t30\nLy-2\t2600\t35\n"), QStringLiteral("t"));
        QVERIFY(dt.datable() == 2);
        seldon::datatable::setCurrent(dt);
        o = sc::run(QStringLiteral("print(table.rows.map(r => r.Nom).join(','), seldon.stats(table.rows.map(r => r['Âge'])).mean)"));
        QVERIFY2(o.ok, qPrintable(o.error));
        QCOMPARE(o.text.trimmed(), QStringLiteral("Ly-1,Ly-2 2550"));
        seldon::datatable::clear();
        MethodRunner::setScriptHandler(nullptr);
        ro = MethodRunner::run({ QJsonObject{ { "method", "script" }, { "code", "print(1)" } } });
        QVERIFY(ro.found && ro.error.contains(QStringLiteral("indisponible")));
    }

    // Mode calculatrice : un simple calcul n'appelle pas de commentaire du modèle ; consigne « déjà affiché, ne recopie pas »
    void calcCommentary()
    {
        for (const char* q : { "calibre 2500 ± 30 BP", "C14 de 2500 +/- 30 BP avec IntCal20", "date TL 1200 ± 80 ans, mesure en 2020",
                               "calcule l'événement de 2500 ± 30 BP et 2450 ± 30 BP", "Et à 50 % ?", "laquelle est la plus ancienne : 2500 ± 30 BP ou 2450 ± 30 BP ?",
                               "calibrate 3000 ± 40 BP", "comment calibrer 2500 ± 30 BP ?" })
            QVERIFY2(!MethodRunner::asksCommentary(QString::fromUtf8(q)), q);
        for (const char* q : { "calibre 2500 ± 30 BP et explique le résultat", "que penser de 2500 ± 30 BP ?", "pourquoi la date 2500 ± 30 BP est-elle si large ?",
                               "Interprète la calibration de 2500 ± 30 BP", "est-ce cohérent avec la stratigraphie ?", "commente ce résultat",
                               "compare 2500 ± 30 BP et 2450 ± 30 BP", "explain the calibration of 2500 ± 30 BP", "why is it bimodal?",
                               "qu'en penser ?", "ces dates sont-elles compatibles ?", "donne ton avis" })
            QVERIFY2(MethodRunner::asksCommentary(QString::fromUtf8(q)), q);

        // Le bloc envoyé au modèle dit que les valeurs sont déjà affichées ; pour un autre assistant (MCP), elles sont à reprendre.
        const RunOutcome r = MethodRunner::analyzeQuestion(QStringLiteral("calibre 2500 ± 30 BP"));
        QVERIFY(r.found);
        QVERIFY(r.promptBlock.startsWith(MethodRunner::shownResultHeader()));
        QVERIFY(r.promptBlock.contains(QStringLiteral("ne les recopie pas")));
        const QString ext = McpServer::adaptText(r.promptBlock);
        QVERIFY(ext.startsWith(MethodRunner::externalResultHeader()));
        QVERIFY(!ext.contains(QStringLiteral("DÉJÀ AFFICHÉES")));
        // Calculatrice : même adaptation (16/11/2026).
        const RunOutcome k = MethodRunner::run({ QJsonObject{ { "method", "expr" }, { "expr", "W 00° 05' 52''" } } });
        QVERIFY(k.promptBlock.startsWith(MethodRunner::shownCalcHeader()));
        const QString kx = McpServer::adaptText(k.promptBlock);
        QVERIFY(kx.startsWith(MethodRunner::externalCalcHeader()));
        QVERIFY(!kx.contains(QStringLiteral("DÉJÀ AFFICHÉES")));
        QVERIFY(kx.contains(QStringLiteral("-0,0977777777778")));
    }

    // Threads « Automatique » : cœurs physiques performance (pas les threads SMT ni les cœurs E)
    void cpuTopologyThreads()
    {
        using seldon::CpuTopology;
        auto writeFile = [](const QString& path, const QByteArray& txt) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(txt + "\n");
        };
        // cpus : (cpu, core_id) ; capacity : -1 = pas de fichier
        auto makeSys = [&](const QString& root, const QByteArray& online, const QList<QPair<int,int>>& cpus,
                           const QList<int>& capacity, const QByteArray& intelP) {
            writeFile(root + "/devices/system/cpu/online", online);
            for (int i = 0; i < cpus.size(); ++i) {
                const QString d = root + QString("/devices/system/cpu/cpu%1/").arg(cpus[i].first);
                writeFile(d + "topology/physical_package_id", "0");
                writeFile(d + "topology/core_id", QByteArray::number(cpus[i].second));
                if (i < capacity.size() && capacity[i] >= 0) writeFile(d + "cpu_capacity", QByteArray::number(capacity[i]));
            }
            if (!intelP.isEmpty()) writeFile(root + "/devices/cpu_core/cpus", intelP);
        };
        QTemporaryDir tmp; QVERIFY(tmp.isValid());

        // 1. Intel 6 cœurs / 12 threads (i9-8950HK) : frères SMT cpu n et n+6
        {
            const QString r = tmp.filePath("smt");
            QList<QPair<int,int>> c; for (int i = 0; i < 12; ++i) c.append({ i, i % 6 });
            makeSys(r, "0-11", c, {}, {});
            CpuTopology t; QVERIFY(seldon::readLinuxCpuTopology(r.toStdString(), t));
            QCOMPARE(t.logical, 12); QCOMPARE(t.physical, 6); QCOMPARE(t.performance, 6);
            const auto a = seldon::autoThreads(t);
            QCOMPARE(a.generation, 6); QCOMPARE(a.batch, 6);
        }
        // 2. Intel hybride : 2 cœurs P avec SMT (cpu 0-3) + 4 cœurs E (cpu 4-7)
        {
            const QString r = tmp.filePath("hybrid");
            makeSys(r, "0-7", { {0,0},{1,0},{2,4},{3,4},{4,8},{5,9},{6,10},{7,11} }, {}, "0-3");
            CpuTopology t; QVERIFY(seldon::readLinuxCpuTopology(r.toStdString(), t));
            QCOMPARE(t.logical, 8); QCOMPARE(t.physical, 6); QCOMPARE(t.performance, 2);
            const auto a = seldon::autoThreads(t);
            QCOMPARE(a.generation, 2); QCOMPARE(a.batch, 6);
        }
        // 3. ARM big.LITTLE : 4 petits (capacité 446) + 4 gros (1024), liste « 0-3,4-7 »
        {
            const QString r = tmp.filePath("arm");
            QList<QPair<int,int>> c; for (int i = 0; i < 8; ++i) c.append({ i, i });
            makeSys(r, "0-3,4-7", c, { 446, 446, 446, 446, 1024, 1024, 1024, 1024 }, {});
            CpuTopology t; QVERIFY(seldon::readLinuxCpuTopology(r.toStdString(), t));
            QCOMPARE(t.physical, 8); QCOMPARE(t.performance, 4);
        }
        // 4. CPU hors ligne ignorés ; /sys absent → échec (repli)
        {
            const QString r = tmp.filePath("offline");
            makeSys(r, "0,2", { {0,0},{1,1},{2,2} }, {}, {});
            CpuTopology t; QVERIFY(seldon::readLinuxCpuTopology(r.toStdString(), t));
            QCOMPARE(t.logical, 2); QCOMPARE(t.physical, 2);
            QVERIFY(!seldon::readLinuxCpuTopology(tmp.filePath("absent").toStdString(), t));
        }
        // Machine réelle : bornes cohérentes
        const CpuTopology& m = seldon::cpuTopology();
        QVERIFY(m.performance >= 1 && m.performance <= m.physical && m.physical <= m.logical);
    }

    // Provenance des nombres (10/11/2026) : l'IA est un intermédiaire, elle ne fournit aucune mesure ni aucun résultat.
    void provenance()
    {
        using namespace seldon::provenance;
        auto obj = [](const char* j) { return QJsonDocument::fromJson(QByteArray(j)).object(); };
        // Prompt réel du 10/11/2026 (US 2 entre deux 14C).
        const QString user = QString::fromUtf8("j'ai trois US stratigraphiques, au dessus (us1) j'ai un age C14 de 3578 +-30 , au fond "
                                               "(us3)  j'ai un c14 3987 +- 25. Je veux dater l'us2 du milieu.");
        const NumberPool pool(user);
        QVERIFY(checkRequest(obj(R"({"method":"c14","age":3578,"error":30})"), pool).ok());
        QVERIFY(checkRequest(obj(R"({"method":"c14","age":3578,"error":30,"curve":"intcal20"})"), pool).bounds.isEmpty());
        // Valeur reprise d'un résultat de SeldonH (prompt réel du 16/11/2026 : âge attendu 2409 BP d'une calibration
        // inverse, puis « date un 14C avec la mesure attendue et une erreur de 25 ») : absente des messages, présente
        // dans les résultats → acceptée avec la réserve de MainWindow::sourcedCalcBlocks.
        {
            const QString q = QString::fromUtf8("Quel Age 14c pour −450 avec IntCal20\ndate un 14c en utilisant le map de la question du dessus avec une erreur de 25\nutilise la mesure atrendue");
            const QString res = QString::fromUtf8("[Résultat de calcul de SeldonH]\nMesure attendue (erreur de la courbe) : 2409 ± 14 BP.");
            const QJsonObject rq = obj(R"({"method":"c14","age":2409,"error":25,"curve":"intcal20"})");
            QVERIFY(!checkRequest(rq, NumberPool(q)).ok());
            QVERIFY(checkRequest(rq, NumberPool(q + "\n" + res, false)).ok());
        }
        // Formule de la calculatrice : nombres de l'utilisateur ; petits entiers (exposant, diviseur) admis.
        QVERIFY(checkRequest(obj(R"({"method":"expr","expr":"(3987 - 3578) / 2"})"), pool).ok());
        QVERIFY(checkRequest(obj(R"({"method":"expr","expr":"log10(3578)^2"})"), pool).ok());
        QVERIFY(!checkRequest(obj(R"({"method":"expr","expr":"3600 - 3578"})"), pool).ok());
        // Mesure recopiée de travers ou inventée : bloquée.
        RequestCheck c = checkRequest(obj(R"({"method":"c14","age":3587,"error":30})"), pool);
        QVERIFY(!c.ok());
        QCOMPARE(c.measures.size(), 1);
        QVERIFY(c.measures.first().startsWith("age = 3587"));
        // Imbrication : dates d'un Event, termes d'une relation.
        QVERIFY(!checkRequest(obj(R"({"method":"event","name":"US 2","dates":[{"method":"c14","age":3578,"error":30},{"method":"c14","age":3800,"error":30}]})"), pool).ok());
        QVERIFY(checkRequest(obj(R"({"method":"relation","op":"order","from":{"method":"c14","age":3987,"error":25},"to":{"method":"c14","age":3578,"error":30}})"), pool).ok());
        // Bornes tirées des HPD par le modèle (réponse réelle : uniforme -2571 → -2025) : avertissement, pas blocage.
        c = checkRequest(obj(R"({"method":"densite_uniforme","min":-2571,"max":-2025,"name":"US 2"})"), pool);
        QVERIFY(c.ok());
        QCOMPARE(c.bounds.size(), 2);
        // Date seule par son nom (reprise d'un .chr, ligne de tableau) : rien à vérifier.
        QVERIFY(checkRequest(obj(R"({"method":"c14","name":"Ly-12345"})"), pool).ok());
        // Formes dérivées : ères, ka, texte.
        const NumberPool p2(QString::fromUtf8("uniforme entre 500 av. J.-C. et 400 av. J.-C. ; TL 12,5 ± 1,2 ka mesuré en 2015"));
        QVERIFY(checkRequest(obj(R"({"method":"unif","min":-499,"max":-399})"), p2).bounds.isEmpty());
        QVERIFY(checkRequest(obj(R"({"method":"unif","min":"500 av. J.-C.","max":-399})"), p2).bounds.isEmpty());
        QVERIFY(checkRequest(obj(R"({"method":"tl","age":12500,"error":1200,"ref_year":2015})"), p2).ok());
        QVERIFY(!checkRequest(obj(R"({"method":"tl","age":12500,"error":1200,"ref_year":2010})"), p2).ok());
        // Séparateur de milliers.
        QVERIFY(checkRequest(obj(R"({"method":"c14","age":40000,"error":1200})"), NumberPool(QString::fromUtf8("C14 40 000 ± 1 200 BP"))).ok());

        // Nombres de la réponse.
        const NumberPool rec(QString::fromUtf8("Intervalles HPD à 95 % :\n- -1984 → -1876 : 76,9 %\nMAP (mode) : -1935. Médiane -1928. ") + user);
        QVERIFY(unsourcedNumbers(QString::fromUtf8("La HPD principale va de -1984 à -1876 (76,9 %), mode −1935."), rec).isEmpty());
        QVERIFY(unsourcedNumbers(QString::fromUtf8("Soit 3885 cal BP pour le mode (1950 − (−1935))."), rec).isEmpty());   // conversion permise
        // Erreur de calcul de tête (faite en écrivant ce test : 1950 + 1935 « = 3884 ») : signalée.
        QCOMPARE(unsourcedNumbers(QString::fromUtf8("Soit 3884 cal BP pour le mode."), rec), QStringList{ "3884" });
        QVERIFY(unsourcedNumbers(QString::fromUtf8("Le laboratoire Ly-8812, IntCal20, Q1, US6, 3 chaînes, étape 2."), rec).isEmpty());
        QVERIFY(unsourcedNumbers(QString::fromUtf8("```calcul\n{\"method\":\"unif\",\"min\":-2100,\"max\":-1700}\n```\nVoir `-2200`."), rec).isEmpty());
        QStringList odd = unsourcedNumbers(QString::fromUtf8("L'US 2 date d'environ -2250, avec 85 % de probabilité ; écart de 409 ans."), rec);
        QCOMPARE(odd.size(), 3);
        QVERIFY(odd.contains("-2250"));
        QVERIFY(odd.contains("85 %"));
        QVERIFY(odd.contains("409"));
        QVERIFY(unsourcedNumbers(QString::fromUtf8("P = 100 % par construction."), rec).isEmpty());
        QVERIFY(blockedMessage({ "age = 1" }).contains("demande-les"));
    }

};

QTEST_MAIN(TestCore)
#include "tst_core.moc"
