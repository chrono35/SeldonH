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


#include "RRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <mutex>

namespace seldon {
namespace rscript {

namespace {

constexpr int kMaxText = 20000;
constexpr int kMaxFigures = 12;
constexpr qint64 kMaxFigureBytes = 8 * 1024 * 1024;
constexpr int kMaxTables = 8;
constexpr int kMaxRows = 10000;

std::mutex gMutex;
Options gOptions;
std::function<bool(QProcess*)> gWait;
std::function<bool(const QString&)> gConfirm;
int gTrust = 0;

bool executable(const QString& path)
{
    const QFileInfo fi(path);
    return fi.exists() && fi.isFile() && fi.isExecutable();
}

// Texte R entre guillemets doubles.
QString rString(const QString& s)
{
    QString e = s;
    e.replace(QLatin1String("\\"), QLatin1String("\\\\")).replace(QLatin1String("\""), QLatin1String("\\\""));
    return QLatin1Char('"') + e + QLatin1Char('"');
}

QVector<QStringList> readTsv(const QString& path)
{
    QVector<QStringList> rows;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return rows;
    const QString all = QString::fromUtf8(f.readAll());
    for (QString line : all.split(QLatin1Char('\n'))) {
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        if (line.isEmpty() && rows.size() > 0) continue;
        rows << line.split(QLatin1Char('\t'));
    }
    return rows;
}

} // namespace

QString locate(const QString& configured)
{
    if (!configured.trimmed().isEmpty()) return executable(configured.trimmed()) ? configured.trimmed() : QString();
#ifdef Q_OS_WIN
    const QString exe = QStringLiteral("Rscript.exe");
#else
    const QString exe = QStringLiteral("Rscript");
#endif
    QString p = QStandardPaths::findExecutable(exe);
    if (!p.isEmpty()) return p;
    QStringList dirs;
#if defined(Q_OS_MACOS)
    dirs << QStringLiteral("/Library/Frameworks/R.framework/Resources/bin") << QStringLiteral("/opt/homebrew/bin")
         << QStringLiteral("/usr/local/bin");
#elif defined(Q_OS_WIN)
    // C:\Program Files\R\R-4.x.y\bin : la version la plus récente.
    for (const QString& root : { QStringLiteral("C:/Program Files/R"), QStringLiteral("C:/Program Files (x86)/R") }) {
        QStringList versions = QDir(root).entryList({ QStringLiteral("R-*") }, QDir::Dirs, QDir::Name);
        std::reverse(versions.begin(), versions.end());
        for (const QString& v : versions) dirs << root + QLatin1Char('/') + v + QStringLiteral("/bin");
    }
#else
    dirs << QStringLiteral("/usr/bin") << QStringLiteral("/usr/local/bin") << QStringLiteral("/opt/R/bin");
#endif
    p = QStandardPaths::findExecutable(exe, dirs);
    return p;
}

void setOptions(const Options& o)
{
    std::lock_guard<std::mutex> l(gMutex);
    gOptions = o;
}

Options options()
{
    std::lock_guard<std::mutex> l(gMutex);
    return gOptions;
}

void setWaitHandler(std::function<bool(QProcess*)> wait) { gWait = std::move(wait); }
void setConfirmHandler(std::function<bool(const QString&)> c) { gConfirm = std::move(c); }
bool confirm(const QString& code) { return TrustUser::active() || (gConfirm && gConfirm(code)); }

TrustUser::TrustUser() { ++gTrust; }
TrustUser::~TrustUser() { --gTrust; }
bool TrustUser::active() { return gTrust > 0; }

QString prelude(const QString& dir, bool hasTable)
{
    QString s;
    s += QStringLiteral("## Prélude de SeldonH (exécution d'un programme R)\n");
    s += QStringLiteral("setwd(%1)\n").arg(rString(dir));
    s += QStringLiteral("options(warn = 1, width = 120)\n");
    s += hasTable ? QStringLiteral("table <- utils::read.delim(\"table.tsv\", check.names = FALSE, stringsAsFactors = FALSE, "
                                   "na.strings = c(\"\", \"NA\"), quote = \"\", comment.char = \"\", fileEncoding = \"UTF-8\")\n")
                  : QStringLiteral("table <- NULL\n");
    s += QStringLiteral(
        "seldon_show <- local({\n"
        "  n <- 0L\n"
        "  function(x, ...) {\n"
        "    x <- as.data.frame(x, check.names = FALSE, stringsAsFactors = FALSE)\n"
        "    n <<- n + 1L\n"
        "    y <- x\n"
        "    y[] <- lapply(y, function(col) gsub(\"[\\t\\r\\n]\", \" \", as.character(col)))\n"
        "    utils::write.table(y, sprintf(\"seldon_table_%02d.tsv\", n), sep = \"\\t\", quote = FALSE, row.names = FALSE,\n"
        "                       na = \"\", fileEncoding = \"UTF-8\")\n"
        "    invisible(x)\n"
        "  }\n"
        "})\n"
        // Un fichier par page et par périphérique (seldon_fig_01_01.svg…) : une nouvelle fenêtre graphique n'écrase rien.
        "local({\n"
        "  k <- 0L\n"
        "  svg_ok <- isTRUE(capabilities(\"cairo\"))\n"
        "  options(device = function(...) {\n"
        "    k <<- k + 1L\n"
        // SVG si R a cairo et que le périphérique s'ouvre (macOS sans XQuartz, etc.), sinon PNG.
        "    ok <- svg_ok && tryCatch({ grDevices::svg(filename = sprintf(\"seldon_fig_%02d_%%02d.svg\", k), width = 7, height = 5,\n"
        "                                              onefile = FALSE); TRUE }, error = function(e) FALSE)\n"
        "    if (!ok) grDevices::png(filename = sprintf(\"seldon_fig_%02d_%%02d.png\", k), width = 1400, height = 1000, res = 200)\n"
        "    invisible(NULL)\n"
        "  })\n"
        "})\n");
    s += QStringLiteral("## Programme\n");
    s += QStringLiteral("source(\"programme.R\", echo = FALSE, print.eval = TRUE, encoding = \"UTF-8\")\n");
    s += QStringLiteral("invisible(grDevices::graphics.off())\n");
    return s;
}

Output run(const QString& code, const script::Input* inPtr, const Options* optsPtr)
{
    Output out;
    QElapsedTimer timer;
    timer.start();
    const Options opts = optsPtr ? *optsPtr : options();
    if (opts.rscript.isEmpty() || !executable(opts.rscript)) {
        out.error = QStringLiteral("R introuvable : installez R (https://cran.r-project.org) ou indiquez le chemin de Rscript dans les "
                                   "Préférences");
        return out;
    }
    QTemporaryDir tmp;
    if (!tmp.isValid()) { out.error = QStringLiteral("dossier temporaire impossible à créer"); return out; }
    const QString dir = QDir::fromNativeSeparators(tmp.path());
    const script::Input in = inPtr ? *inPtr : script::currentInput();

    // Données : en-têtes uniques et cases normalisées (nombres au point décimal, VRAI/FAUX → TRUE/FALSE, vide/NA → vide).
    if (in.isValid()) {
        QFile f(dir + QStringLiteral("/table.tsv"));
        if (!f.open(QIODevice::WriteOnly)) { out.error = QStringLiteral("écriture du tableau impossible"); return out; }
        QString t = script::columnKeys(in.headers).join(QLatin1Char('\t')) + QLatin1Char('\n');
        for (const QStringList& r : in.rows) {
            QStringList cells;
            for (int i = 0; i < in.headers.size(); ++i) cells << script::plainCell(i < r.size() ? r[i] : QString());
            t += cells.join(QLatin1Char('\t')) + QLatin1Char('\n');
        }
        f.write(t.toUtf8());
    }
    {
        QFile f(dir + QStringLiteral("/programme.R"));
        if (!f.open(QIODevice::WriteOnly)) { out.error = QStringLiteral("écriture du programme impossible"); return out; }
        f.write(code.toUtf8());
        f.write("\n");
    }
    {
        QFile f(dir + QStringLiteral("/main.R"));
        if (!f.open(QIODevice::WriteOnly)) { out.error = QStringLiteral("écriture du prélude impossible"); return out; }
        f.write(prelude(dir, in.isValid()).toUtf8());
    }

    QProcess p;
    p.setWorkingDirectory(dir);
    // Langue en UTF-8 : une application lancée depuis le Finder (ou un test) n'hérite souvent d'aucune langue, et R écrit
    // alors les accents sous la forme <U+00EA> (messages, cat(), tableaux). La langue des messages reste celle de l'utilisateur.
    {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        auto utf8 = [](const QString& v) {
            return v.contains(QLatin1String("UTF-8"), Qt::CaseInsensitive) || v.contains(QLatin1String("utf8"), Qt::CaseInsensitive);
        };
        const QString ctype = env.contains(QStringLiteral("LC_ALL")) ? env.value(QStringLiteral("LC_ALL"))
                            : env.contains(QStringLiteral("LC_CTYPE")) ? env.value(QStringLiteral("LC_CTYPE"))
                                                                       : env.value(QStringLiteral("LANG"));
        if (!utf8(ctype)) {
            if (env.contains(QStringLiteral("LC_ALL"))) env.remove(QStringLiteral("LC_ALL"));
#if defined(Q_OS_MACOS)
            env.insert(QStringLiteral("LC_CTYPE"), QStringLiteral("en_US.UTF-8"));
            if (!env.contains(QStringLiteral("LANG"))) env.insert(QStringLiteral("LANG"), QStringLiteral("fr_FR.UTF-8"));
#elif !defined(Q_OS_WIN)
            env.insert(QStringLiteral("LC_CTYPE"), QStringLiteral("C.UTF-8"));
#endif
        }
        p.setProcessEnvironment(env);
    }
    p.setProcessChannelMode(QProcess::SeparateChannels);
    p.start(opts.rscript, { QStringLiteral("--no-save"), QStringLiteral("--no-restore"), QStringLiteral("--no-init-file"),
                            QStringLiteral("main.R") });
    if (!p.waitForStarted(15000)) {
        out.error = QStringLiteral("Rscript n'a pas pu démarrer (%1)").arg(p.errorString());
        return out;
    }
    QTimer limit;
    limit.setSingleShot(true);
    QObject::connect(&limit, &QTimer::timeout, &p, [&] { out.timedOut = true; p.kill(); });
    limit.start(std::max(1, opts.timeoutSec) * 1000);
    if (p.state() != QProcess::NotRunning) {
        if (gWait) {
            out.cancelled = gWait(&p);
            if (out.cancelled && p.state() != QProcess::NotRunning) { p.kill(); p.waitForFinished(5000); }
        } else {
            QEventLoop loop;
            QObject::connect(&p, &QProcess::finished, &loop, &QEventLoop::quit);
            if (p.state() != QProcess::NotRunning) loop.exec();
        }
    }
    limit.stop();
    if (p.state() != QProcess::NotRunning) p.waitForFinished(5000);
    out.ms = int(timer.elapsed());

    QString stdOut = QString::fromUtf8(p.readAllStandardOutput());
    const QString stdErr = QString::fromUtf8(p.readAllStandardError()).trimmed();
    if (stdOut.size() > kMaxText) { stdOut.truncate(kMaxText); out.truncated = true; }
    out.text = stdOut;

    if (out.timedOut) {
        out.error = QStringLiteral("programme R arrêté : délai maximal de %1 s dépassé (réglable dans les Préférences)").arg(opts.timeoutSec);
    } else if (out.cancelled) {
        out.error = QStringLiteral("programme R arrêté par l'utilisateur");
    } else if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
        QString e = stdErr.isEmpty() ? QStringLiteral("R s'est arrêté (code %1)").arg(p.exitCode()) : stdErr;
        e.remove(QStringLiteral("Exécution arrêtée")).remove(QStringLiteral("Execution halted"));
        out.error = e.trimmed().right(1500);
    } else {
        out.ok = true;
        out.warnings = stdErr.right(3000);
    }

    // Tableaux (seldon_show) et figures, même après une erreur (ce qui a été produit avant).
    const QDir d(dir);
    for (const QString& n : d.entryList({ QStringLiteral("seldon_table_*.tsv") }, QDir::Files, QDir::Name)) {
        if (out.tables.size() >= kMaxTables) { out.truncated = true; break; }
        const QVector<QStringList> rows = readTsv(d.filePath(n));
        if (rows.isEmpty()) continue;
        script::Grid g;
        g.headers = rows.first();
        for (int i = 1; i < rows.size() && g.rows.size() < kMaxRows; ++i) g.rows << rows[i];
        if (rows.size() - 1 > kMaxRows) out.truncated = true;
        out.tables << g;
    }
    for (const QString& n : d.entryList({ QStringLiteral("seldon_fig_*.svg"), QStringLiteral("seldon_fig_*.png") }, QDir::Files, QDir::Name)) {
        if (out.figures.size() >= kMaxFigures) { out.truncated = true; break; }
        QFile f(d.filePath(n));
        if (f.size() == 0 || f.size() > kMaxFigureBytes || !f.open(QIODevice::ReadOnly)) continue;
        Figure fig;
        fig.data = f.readAll();
        fig.svg = n.endsWith(QLatin1String(".svg"));
        fig.name = n;
        out.figures << fig;
    }
    return out;
}

} // namespace rscript
} // namespace seldon
