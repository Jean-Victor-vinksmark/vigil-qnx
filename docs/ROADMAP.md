# Roadmap et répartition des tâches

**Deadline Devpost : 15 décembre 2026, 14h00 EST (20h00 heure de Cotonou).** On vise un rendu complet le **13 décembre**, pour garder 2 jours de marge pour la vidéo et les imprévus.

## Jalons

| Date | Jalon | Critère de réussite |
|---|---|---|
| 23 nov | **J0 : setup** | Les 5 membres compilent et lancent `sensor-rm` sur QEMU (voir [SETUP.md](SETUP.md)) |
| 30 nov | **J1 : chaîne critique** | `sensor-rm` → `vitals-core` à 250 Hz, jitter mesuré, `guardian` redémarre le capteur, `chaos.sh kill` fonctionne |
| 6 déc | **J2 : système complet** | Calcul du HR + alarmes, dashboard live, anomaly v1 (règles), heartbeats guardian |
| 10 déc | **J3 : polish** | Comparaison Linux (bonus), Raspberry Pi 5 si dispo, codelab rédigé |
| 13 déc | **J4 : rendu** | Vidéo < 3 min sur YouTube, Devpost rempli, repo public, README final |
| 15 déc | Deadline | On soumet au plus tard le 14 au soir |

## Workstreams (à répartir en réunion)

Chaque workstream a **un responsable**. Les autres membres peuvent aider, mais le responsable décide et merge.

### W1 : Noyau temps réel (`vitals-core`)
**Responsable :** Jean-Victor (détails : [VITALS-CORE.md](VITALS-CORE.md))
- [x] Détection des pics R (Pan-Tompkins simplifié) → HR
- [x] Logique d'alarmes (HR < 40 / > 140, SpO2 < 90 %, asystolie > 4 s), avec trois niveaux de priorité
- [x] Histogramme de jitter (buckets de 10 µs) exposé à telemetry (graphes QNX à enregistrer sur la cible)
- [x] Serveur `name_attach("vigil/core")` pour `GET_STATE` (voir ARCHITECTURE §3.2)
- [x] Choisir et documenter les priorités finales ; vérifier si QNX 8.0 propose une isolation de budget CPU (partitions) utilisable → [PRIORITIES.md](PRIORITIES.md) (mesures à faire sur la cible)

### W2 : Driver et capteur (`sensor-rm`)
**Responsable :** Darel
- [x] Rejouer des scénarios : rythme normal, tachycardie, bradycardie, FA (fibrillation auriculaire), désaturation (choisis par `devctl` ou en écrivant dans `/dev/vigil/ctl`)
- [x] Ajouter du bruit réaliste et la respiration
- [ ] Bonus : vrai capteur MAX30102 en I2C sur Raspberry Pi 5 (pas fait : dans « What's next »)
- [x] Tests : `cat`, `devctl`, plusieurs clients en parallèle → [SENSOR-TESTS.md](SENSOR-TESTS.md)

### W3 : Résilience (`guardian` + `chaos`)
**Responsable :** Raoul
- [x] Heartbeats par pulses → détection des process bloqués (ARCHITECTURE §3.4)
- [x] Budget de redémarrages et escalade
- [x] Logs via `slog2`
- [x] Hog CPU en C (priorité configurable) à la place de la boucle shell
- [x] Scénario `chaos.sh demo` qui enchaîne toutes les pannes pour la vidéo

### W4 : Telemetry et dashboard
**Responsable :** Shalom
- [x] `telemetry` : agrégation + JSON lines sur TCP 7070
- [x] Petit pont host (WebSocket) si besoin
- [x] `dashboard/` : tracé ECG défilant, jauge de jitter, compteur `missed`, timeline des redémarrages, bandeau d'alarmes
- [x] Rendu propre pour la vidéo (dark, lisible en 1080p)

### W5 : IA, docs et pitch (`anomaly` + Devpost)
**Responsable :** Yanis
- [x] `anomaly` v1 : règles sur les intervalles RR (irrégularité → FA suspectée)
- [x] `anomaly` v2 (bonus) : petit modèle entraîné hors ligne sur des données synthétiques, exporté en C
- [x] Codelab ([CODELAB.md](CODELAB.md)) pour viser le bonus *Best Codelab*
- [x] Script vidéo ([DEMO.md](DEMO.md)), montage, texte Devpost ([SUBMISSION.md](SUBMISSION.md))

## Règles d'équipe

- Une branche par tâche (`w1/r-peak`, `w4/dashboard-ecg`, …), PR vers `main`, avec au moins une relecture.
- `include/vigil/protocol.h` est le contrat commun : toute modification doit être annoncée à toute l'équipe.
- Point d'équipe de 15 min tous les deux jours : ce qui est fait, ce qui bloque.
