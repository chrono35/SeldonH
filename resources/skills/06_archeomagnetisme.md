---
name: Archéomagnétisme
description: Datation par inclinaison, déclinaison et intensité, courbes de référence, réduction au site
keywords: archeomagnetisme, archeomagnetique, paleomagnetisme, inclinaison, declinaison, intensite, alpha95, courbe de reference, champ magnetique, vgp, relocate, reduction, archaeomagnetism, archaeomagnetic, archeomagnetic, palaeomagnetism, paleomagnetism, inclination, declination, intensity, reference curve, magnetic field, geomagnetic
priority: 3
---
- On mesure l'inclinaison I, la déclinaison D (et/ou l'intensité F) de l'aimantation thermorémanente d'une structure cuite, avec son incertitude (α95 pour la direction).
- La date est obtenue en comparant les mesures à une **courbe de variation séculaire** valable pour un site de référence (par exemple Paris).
- Les mesures faites ailleurs doivent être **réduites au site de référence** avant comparaison (pôle géomagnétique virtuel pour I et D, moment dipolaire pour F). Demande les coordonnées du site de mesure ; site de référence non précisé : **Paris, 48.856614° N, 2.3522219° E** (celui des courbes par défaut).
- Le résultat d'une datation archéomagnétique est une distribution (souvent plusieurs intervalles) : même prudence que pour le radiocarbone.
- Dans ChronoModel, plugin « AM » (date individuelle) ou courbe de référence construite dans le modèle ; ne jamais inventer des valeurs de courbe.
- SeldonH sait dater une mesure (I, D, F, ID, IF, IDF) avec les courbes intégrées (Paris : `gal2002sph2014_i`, `gal2002sph2014_d`, `eurw_2017_f` ; Bulgarie : `bulgaria_i`, `bulgaria_d`, `bulgaria_f` ; noms exacts à écrire dans `curve_i`, `curve_d`, `curve_f`) : fournir inclinaison, déclinaison, α95 et/ou intensité ± erreur (µT) ; l'application calcule (voir fiche « Outils de calcul intégrés »). Hors du site de référence, réduis d'abord la mesure avec la calculatrice (bloc « calcul », `"method":"expr"`), coordonnées en degrés décimaux telles qu'écrites par l'utilisateur :
  - inclinaison seule : `ReducGAD(<I>; <latitude du site>; <latitude de référence>)` ;
  - déclinaison et inclinaison : `ReducVGP(<lat site>; <lon site>; <D>; <I>; <lat réf>; <lon réf>)` ;
  - intensité : `ReducVADM(<F>; <lat site>; <lat réf>)`.
  Référence non donnée : omets `<lat réf>` (et `<lon réf>`) ; SeldonH réduit à Paris.
  α95 est conservé. Puis date la valeur réduite (méthode `am`).
