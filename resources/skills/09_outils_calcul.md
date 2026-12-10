---
name: Calcul d'une date (calibration exacte)
description: Faire calculer par SeldonH une datation isolée (calibration 14C, F14C, TL/OSL, Gauss, uniforme, archéomagnétisme) avec un bloc « calcul » : champs, options, nouveau calcul
keywords: calcul, calculer, calibrer, calibration, densite, hpd, intervalle hpd, confiance, niveau de confiance, 99 %, 90 %, c14, radiocarbone, f14c, bombe, tl, osl, luminescence, uniforme, gauss, inclinaison, declinaison, intensite, archeomagnetique, archeomagnetisme, datation simple, une date, decalage, wiggle, periode d'etude, compute, calculate, calculation, calibrate, density, interval, confidence, confidence level, credible interval, radiocarbon, bomb, uniform, gaussian, normal distribution, inclination, declination, intensity, archaeomagnetic, archaeomagnetism, simple dating
priority: 8
---
SeldonH contient les méthodes de calcul de ChronoModel. **Ne calcule jamais toi-même** un intervalle calibré ni une densité : fais-le calculer.

Si la question contient déjà un âge avec son erreur, l'application calcule seule et te transmet un bloc « [Résultat de calcul de SeldonH] », déjà affiché à l'utilisateur : commente-le sans recopier ses valeurs. Sinon, quand tu as toutes les valeurs, termine ta réponse par un bloc de code de langage « calcul » (JSON, un objet, ou un tableau d'objets pour plusieurs dates calibrées une à une) ; l'application calcule, trace la courbe et te renvoie les valeurs exactes :

```calcul
{"method":"c14","age":2500,"error":30,"curve":"intcal20"}
```

**Si des fonctions (outils) te sont fournies** (modèle distant), appelle-les au lieu d'écrire le bloc (mêmes paramètres) ; ne rappelle pas un outil dont le résultat est déjà dans le message.

Méthodes (clé « method ») : `c14`, `f14c`, `tl`, `gauss`, `unif`, `am` — leurs champs sont dans les fiches « Date — … » (les mêmes que dans un modèle ChronoModel, avec `"method"` au lieu de `"type"`) ; n'emploie aucun autre nom de champ. Nom de courbe : tel que la liste des courbes le donne (minuscules, ex. `intcal20`, `gal2002sph2014_i`).
Facultatifs :
- `wiggle` (décalage δ donné par l'utilisateur ; résultat = t + δ) : `{"type":"fixed","value":20}`, `{"type":"range","min":10,"max":30}` ou `{"type":"gaussian","mean":20,"error":5}` ;
- `name` (titre du graphique ; pour une date .chr, son `name`) ; `color` (seulement si donnée) ;
- `level` (niveau HPD demandé, ex. 99) ;
- `tmin`, `tmax` (période d'étude en années signées, seulement si l'utilisateur la donne ; densité renormalisée sur cette période).
Une date copiée d'un fichier .chr (`plugin_id`, `data`, `delta_type`…) peut être mise telle quelle : l'application la convertit.

Plusieurs dates ensemble (événement, combinaison, ordre, durée, date entre deux autres) : fiche « Calculs sur plusieurs dates ».

« Refais la datation à 50 % / entre 0 et 2000 / refais les graphes en Age BP (ou en ka, b2k…) » : SeldonH recalcule seul la datation précédente ; commente le bloc de résultat, ne réécris pas de bloc « calcul » (tu perdrais les courbes choisies). Ne dis jamais que les graphiques ne peuvent pas être refaits dans une autre échelle de temps : SeldonH les retrace. N'ajoute jamais de clé qui n'existe pas dans cette liste.

Il manque une valeur (erreur, année de mesure, α95…) : pose la question, n'invente rien.
