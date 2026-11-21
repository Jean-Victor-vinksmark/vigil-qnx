# Contribuer à Vigil

## Workflow Git

1. Partir de `main` à jour : `git switch main && git pull`
2. Créer une branche nommée d'après le workstream : `git switch -c w1/r-peak-detection`
3. Faire des petits commits clairs, en anglais, au format `type(scope): message`
   - ex. `feat(vitals-core): add R-peak detection`, `fix(sensor-rm): handle short reads`, `docs: update setup`
4. `git push -u origin <branche>`, puis ouvrir une PR vers `main`
5. Une relecture minimum par un autre membre avant le merge
6. On ne pousse jamais directement sur `main`

## Code

- C11 (`-std=gnu11`), sans warnings avec `-Wall -Wextra`
- 4 espaces, pas de tabs (sauf dans le Makefile), voir `.editorconfig`
- Chaque fichier source commence par un commentaire qui explique son rôle
- Le code spécifique à QNX est commenté : expliquer *pourquoi* on utilise telle API QNX (les juges lisent le code)

## Le contrat commun

`include/vigil/protocol.h` est partagé par tous les process. Toute modification doit être annoncée sur le groupe d'équipe avant le merge.

## Tester

- Sur QNX : `make && scp build/x86_64/* root@<vm>:/tmp/`, puis lancer `guardian`
- Sans QNX : `make host` (guardian et stubs uniquement)
