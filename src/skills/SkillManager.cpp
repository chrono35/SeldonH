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

#include "SkillManager.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>

namespace seldon {

QString SkillManager::normalize(const QString& s)
{
    const QString d = s.toLower().normalized(QString::NormalizationForm_D);
    QString out;
    out.reserve(d.size());
    for (const QChar c : d)
        if (c.category() != QChar::Mark_NonSpacing) out.append(c);
    return out.normalized(QString::NormalizationForm_C);
}

bool SkillManager::parse(const QString& id, const QString& text, const QString& origin, Skill& out)
{
    QString t = text;
    t.replace("\r\n", "\n");
    out = Skill();
    out.id = id;
    out.origin = origin;
    out.name = id;

    if (t.startsWith("---\n")) {
        const int end = t.indexOf("\n---", 4);
        if (end > 0) {
            const QString head = t.mid(4, end - 4);
            for (const QString& line : head.split('\n')) {
                const int c = line.indexOf(':');
                if (c <= 0) continue;
                const QString key = line.left(c).trimmed().toLower();
                QString val = line.mid(c + 1);
                const int hash = val.indexOf(" #");           // commentaire de fin de ligne
                if (hash >= 0) val = val.left(hash);
                val = val.trimmed();
                if (key == "name")             out.name = val;
                else if (key == "description") out.description = val;
                else if (key == "always")      out.always = (val.toLower() == "true" || val == "1");
                else if (key == "priority")    out.priority = val.toInt();
                else if (key == "keywords") {
                    for (const QString& k : val.split(',', Qt::SkipEmptyParts)) {
                        const QString n = normalize(k.trimmed());
                        if (!n.isEmpty()) out.keywords << n;
                    }
                }
            }
            t = t.mid(end + 4);
        }
    }
    out.body = t.trimmed();
    return !out.body.isEmpty();
}

static void loadDir(const QString& dirPath, const QString& origin, QHash<QString, Skill>& into)
{
    const QDir dir(dirPath);
    const QFileInfoList files = dir.entryInfoList({ "*.md" }, QDir::Files, QDir::Name);
    for (const QFileInfo& fi : files) {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) continue;
        Skill s;
        if (SkillManager::parse(fi.completeBaseName(), QString::fromUtf8(f.readAll()), origin, s))
            into.insert(s.id, s);       // le dossier utilisateur, lu en second, remplace l'intégré
    }
}

int SkillManager::reload(const QString& userDir)
{
    userDir_ = userDir;
    QHash<QString, Skill> map;
    loadDir(QStringLiteral(":/skills"), QStringLiteral("intégrée"), map);
    if (!userDir.isEmpty()) {
        QDir().mkpath(userDir);
        loadDir(userDir, QStringLiteral("utilisateur"), map);
    }
    skills_ = map.values();
    std::sort(skills_.begin(), skills_.end(), [](const Skill& a, const Skill& b) { return a.id < b.id; });
    return skills_.size();
}

namespace {
// `k` figure dans `q` à partir d'un début de mot (« courbes » trouve « courbe », pas « graph » dans « stratigraphique »).
bool startsWord(const QString& q, const QString& k)
{
    for (qsizetype i = q.indexOf(k); i >= 0; i = q.indexOf(k, i + 1))
        if (i == 0 || !q.at(i - 1).isLetterOrNumber()) return true;
    return false;
}
} // namespace

QList<SkillMatch> SkillManager::select(const QString& question, int maxChars, const QStringList& exclude,
                                       const QStringList& pinned, QStringList* dropped) const
{
    const QString q = normalize(question);
    // Mots de la question : ceux de plus de 3 lettres comptent aussi pour le titre et la description ; les mots courts
    // (« 14c », « bp », « tl », « hpd », « ess », « csv ») ne servent qu'aux mots-clés courts, en mot entier exact.
    QSet<QString> qWords, qShort;
    for (const QString& x : q.split(QRegularExpression("[^a-z0-9]+"), Qt::SkipEmptyParts)) {
        if (x.size() > 3) qWords.insert(x);
        else if (x.size() >= 2) qShort.insert(x);
    }

    QList<SkillMatch> scored;
    for (const Skill& s : skills_) {
        if (s.always || pinned.contains(s.id) || exclude.contains(s.id)) continue;

        // Correspondances en début de mot seulement : « graph » ne doit pas venir de « stratigraphiques », ni « fond » de
        // « profondeur » (prompt réel du 12/11/2026 : fiches « Tracer des courbes » et « âge-profondeur » sans raison).
        int score = 0;
        for (const QString& k : s.keywords) {
            if (k.contains(' ')) { if (startsWord(q, k)) score += 4; }
            else if (qWords.contains(k)) score += 3;
            else if (k.size() <= 3 && qShort.contains(k)) score += 3;   // mot-clé court : mot entier seulement (02/12/2026 :
                                                                          // « 14c », « hpd », « ess » ne trouvaient jamais leur fiche)
            else if (k.size() > 4 && startsWord(q, k)) score += 2;     // préfixe / pluriel
        }
        if (score == 0) continue;                                   // aucun mot-clé : la description seule ne suffit pas
        // Un peu de recouvrement avec le titre et la description (mots entiers).
        const QStringList nd = normalize(s.name + ' ' + s.description).split(QRegularExpression("[^a-z0-9]+"), Qt::SkipEmptyParts);
        for (const QString& w : qWords)
            if (nd.contains(w)) score += 1;
        scored.append({ &s, score * 10 + s.priority });
    }
    std::sort(scored.begin(), scored.end(), [](const SkillMatch& a, const SkillMatch& b) { return a.score > b.score; });

    QList<SkillMatch> out;
    int used = 0;
    for (const QString& id : pinned) {
        for (const Skill& s : skills_) {
            if (s.id != id || s.always) continue;
            out.append({ &s, 1000000 });
            used += s.body.size();
        }
    }
    for (const SkillMatch& m : std::as_const(scored)) {
        if (used + m.skill->body.size() > maxChars) {             // on essaie les suivantes, plus courtes
            if (dropped && maxChars > 0) *dropped << QStringLiteral("%1 (%2 car.)").arg(m.skill->id).arg(m.skill->body.size());
            continue;
        }
        out.append(m);
        used += m.skill->body.size();
    }
    return out;
}

QString SkillManager::alwaysText() const
{
    QString s;
    for (const Skill& k : skills_)
        if (k.always) s += k.body + "\n\n";
    return s.trimmed();
}

QString SkillManager::format(const QList<SkillMatch>& m)
{
    QString s;
    for (const SkillMatch& x : m) {
        s += QStringLiteral("### %1\n%2\n\n").arg(x.skill->name, x.skill->body);
    }
    return s.trimmed();
}

} // namespace seldon
