> Mise a jour 0.4.0 BETA : lire README-ADAPTIVE-BPM.txt en priorite. Le document ci-dessous decrit la base 0.3.9, avant le nouveau moteur et les correctifs.

# PALM SAMPLING ENGINE 0.3.9 — macOS port (candidat)

Ce ZIP est le projet source complet adapté depuis 0.3.9 OBS Capture, pas un PKG compilé. Il ne modifie pas ton dossier Windows. Il inclut un générateur de PKG natif et un workflow GitHub Actions pour les deux architectures. Le moteur audio Core.cpp/Core.h et les tests historiques sont identiques à la version Windows.

## Depuis Windows (CMD + GitHub)
1. Extraire ce ZIP dans un dossier neuf, distinct de BASample_v0.1. Créer un dépôt GitHub **privé** vide, sans README, et y envoyer tous les fichiers, y compris `.github/workflows/mac-setup.yml`.
2. Depuis le dossier extrait, dans CMD avec Git installé :
```
git init
git add .
git commit -m "PALM macOS port 0.3.9"
git branch -M main
git remote add origin https://github.com/VOTRE-COMPTE/VOTRE-DEPOT.git
git push -u origin main
```
Remplacer l'URL par celle du dépôt. Git peut demander une authentification. Ne jamais mettre un token ou certificat dans le dépôt.
3. GitHub > Actions > Build PALM macOS Setup > Run workflow. Le workflow utilise deux machines macOS natives (arm64 et Intel). Les minutes macOS peuvent être décomptées du quota du dépôt privé.
4. Une fois les jobs verts, télécharger les artefacts PALM-macOS-arm64 et PALM-macOS-x86_64 (ZIP contenant le PKG). Ne pas considérer un build échoué comme un installateur valide. Les logs d'échec sont dans Actions.

## Depuis un Mac de développement
Prérequis développeur uniquement : Xcode / Command Line Tools, Homebrew, CMake, Git et Python 3. Installer CMake avec `brew install cmake` si absent. Puis lancer dans le Terminal depuis ce dossier : `bash ./Build-Mac-Setup.command`. Le script installe les dépendances build FFmpeg/Deno via Homebrew, récupère le SDK ONNX Runtime 1.22.0, vérifie le checksum publié de yt-dlp, compile/teste puis assemble un PKG dans `dist/`. Il faut un Mac natif de chaque architecture pour générer les deux packages localement. Ne pas lancer Terminal via Rosetta.

## Utilisateur final
Installer le PKG de son architecture (Apple Silicon ou Intel), pas les deux. Cible initiale macOS 15+. Les fichiers VST3 et Audio Unit sont installés dans `/Library/Audio/Plug-Ins/VST3` et `/Library/Audio/Plug-Ins/Components`. FL Studio / Ableton : scanner VST3 ; Logic : AU. Compatibilité DAW à tester. Le Setup inclut FFmpeg/FFprobe, yt-dlp, Deno et l'exécutable natif CPU ONNX Runtime avec bibliothèques relocalisées. Pas de Homebrew, Python ou Xcode requis côté utilisateur final. Le modèle HTDemucs 90,6 Mo reste facultatif, téléchargé et vérifié à la demande via ENGINES. Le cache média utilisateur reste sous BASample, dans le dossier Application Support fourni par JUCE. Pas de GPU DirectML sur Mac; pas d'accélération CoreML dans ce candidat. Le téléchargement vidéo et OBS doivent être testés sur Mac réel.

## Signature et distribution
Par défaut PKG non signé Developer ID (binaire ad hoc) pour tests. Ne pas conseiller aux utilisateurs de désactiver Gatekeeper. Pour une distribution normale, configurer un certificat Developer ID Application, un Developer ID Installer et un profil notarytool dans le trousseau d'un Mac de build, puis définir PALM_APP_SIGN_ID, PALM_INSTALLER_SIGN_ID, PALM_NOTARY_PROFILE avant de relancer le script. Les packages GitHub par défaut ne sont pas notarizés. Examiner également THIRD-PARTY-MAC.txt et fournir les licences/sources correspondantes avant publication. Les binaires et dépendances Homebrew peuvent avoir une version macOS minimale plus récente que le plugin. Tester sur un Mac vierge, sans Homebrew, avec le DAW et OBS, et vérifier le modèle, les chemins, le focus clavier, l'ouverture de projets, les téléchargements autorisés et la taille de cache. Les anciens projets Windows ne retrouveront pas automatiquement des médias stockés dans un chemin Windows; migrer les fichiers.

## Tests réalisés dans l'environnement Linux
- CMake Release : core + install_progress, 2/2 tests passés.
- DSP natif et WAV seek : 2/2 tests passés.
- Syntaxe Bash du build et compilation syntaxique Python du relocaliseur : OK.
- Core.cpp et Core.h identiques octet par octet à 0.3.9.
- Non réalisés : compilation JUCE/AU/VST3 macOS, exécution ONNX réelle, validation auval/DAW, intégration OBS, build PKG et signature/notarisation. Ce port est une base de build réelle mais pas une release validée.
