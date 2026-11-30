---
name: Programmes R (exécutés par le logiciel R de l'utilisateur)
description: Faire exécuter un programme R par Rscript, installé sur l'ordinateur de l'utilisateur : tableaux, figures (plot, hist, ggplot2), paquets R (rcarbon, ArchaeoPhases…)
keywords: r, en r, avec r, programme r, langage r, script r, code r, rscript, ggplot, ggplot2, rcarbon, archaeophases, bchron, data.frame, dataframe, boxplot, histogramme, figure, graphique
priority: 7
---
**R n'est utilisé que si l'utilisateur le demande** (R, un paquet R, ggplot2…). Sinon, préfère un programme JavaScript (fiche « Programmes sur des données »). SeldonH exécute le programme avec le R de l'utilisateur, qui **confirme chaque exécution** ; le résultat vient de l'exécution, jamais de toi. Outil `executer_r` (modèle distant), ou bloc :
```r
hist(table$Inc, main = "Inclinaisons", xlab = "Inc (°)", col = "steelblue")
seldon_show(aggregate(Inc ~ Posi, data = table, FUN = mean))
```
**Données** : le data.frame `table` (NULL si rien n'a été donné), colonnes aux noms exacts du bloc « [Données gardées par SeldonH…] » (en double : « dec_2 ») ; nombres déjà lus, NA pour les cases vides. Écris `table$Inc` ou `table[["L1 inc"]]` (noms avec espaces). Ne recopie jamais les valeurs dans le programme.
**Afficher** : `cat()` / `print()` pour du texte ; `seldon_show(df)` pour un tableau (export CSV) ; **chaque graphique** (`plot`, `hist`, `boxplot`, un objet ggplot affiché…) est enregistré et montré dans le panneau de graphiques, avec une vignette : n'appelle ni `png()`, ni `pdf()`, ni `dev.off()`.
**Paquets** : seulement ceux déjà installés (`library(ggplot2)`) ; n'installe rien (`install.packages` interdit) ; si un paquet manque, dis-le à l'utilisateur.
Délai maximal réglé dans les Préférences ; R n'est pas isolé : pas d'écriture de fichiers hors du dossier courant, pas de réseau.
Demande ambiguë : demande d'abord ce qui est voulu. Du code de l'utilisateur sans les lignes ```r et ``` n'est pas exécuté : dis-le. Après le résultat, ne le recopie pas et ne décris pas les figures (tu ne les vois pas).
