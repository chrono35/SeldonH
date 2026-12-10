---
name: Calculs sur plusieurs dates (événement, combinaison, ordre, durée, intervalle)
description: Faire calculer par SeldonH ce qui relie plusieurs datations : événement MCMC, combinaison, ordre, durée ou écart, date entre deux dates, appartenance à un intervalle, densités superposées
keywords: event, evenement, evenements, mcmc, recuit, annealing, convergence, rhat, ess, chaines, iterations, combiner, combinaison, plusieurs dates, plusieurs datations, ensemble, meme evenement, duree, duree entre, ecart, ecart entre, intervalle entre, entre deux dates, date entre, ordre, plus ancienne, plus recente, anterieur, posterieur, appartenance, dans l'intervalle, superposer, superposees, comparer, comparaison, several dates, multiple dates, duration, interval between, between two dates, order, older, younger, overlay, compare
priority: 8
---
SeldonH calcule ce qui relie plusieurs datations. **Ne calcule jamais toi-même** une durée, un écart, une probabilité d'ordre ou une date d'événement : fais-le calculer (bloc « calcul » ou outil, mêmes paramètres). Chaque datation s'écrit comme dans la fiche « Calcul d'une date » (`{"method":"c14","age":2500,"error":30}`…), avec les champs des fiches « Date — … ».

Choisir le calcul :
- **Plusieurs dates calibrées une à une** (comparer, voir côte à côte) : tableau d'objets `[{…},{…}]` ; `"layout":"overlay"` seulement si l'utilisateur veut les densités superposées (sinon une par ligne).
- **Événement** (plusieurs datations d'un même événement archéologique, Event de ChronoModel, MCMC) : `{"method":"event","name":"US 12","dates":[{"method":"c14","age":2500,"error":30},{"method":"tl","age":2600,"error":90,"ref_year":2015}]}` ; facultatifs `tmin`, `tmax`, `level`, `mcmc` seulement si l'utilisateur les donne (`num_iter`, `num_burn`, `num_proc` ; « sans recuit » → `{"anneal_recurrence":0}`). Le résultat donne θ, la dispersion propre σ_i de chaque date et la convergence (R̂, ESS) : commente-les.
- **Combinaison** (plusieurs mesures d'une même date : même échantillon, même objet) : `combine` ; fiche « Combinaison, traces MCMC et calibration inverse ». Une combinaison n'est pas un événement : elle ne prévoit aucune dispersion propre.
- **Ordre, durée ou écart, date entre deux dates, appartenance à un intervalle** : `relation` (`op` : order, duration, between, inside…), entre datations, colonnes des traces jointes ou années fixes ; fiche « Relations entre dates ».
- **Durées et dates sur les traces MCMC** d'un calcul ChronoModel joint : fiche « Combinaison, traces MCMC et calibration inverse ».
- **Dates d'un tableau joint** : outil `tableau` (fiche « Tableaux de datations ») ; n'écris pas les valeurs.

Les dates calibrées une à une ignorent la stratigraphie : un ordre connu entre couches se traite dans un modèle ChronoModel (contraintes), pas par des calibrations séparées. Il manque une valeur : pose la question, n'invente rien.
