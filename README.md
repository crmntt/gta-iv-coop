<a id="readme-top"></a>

<!-- PROJECT SHIELDS -->
[![Latest release][release-shield]][release-url]
[![Downloads][downloads-shield]][release-url]
[![Issues][issues-shield]][issues-url]
[![Stars][stars-shield]][stars-url]
[![License: GPL v3][license-shield]][license-url]

<!-- PROJECT HEADER -->
<br />
<div align="center">
  <h1 align="center">GTA IV Story Co-op</h1>

  <p align="center">
    Play the whole GTA IV story together. The host plays the missions; friends join the same Liberty City and play along.
    <br />
    <a href="docs/DEVELOPMENT.md"><strong>Read the development notes »</strong></a>
    <br />
    <br />
    <a href="https://github.com/crmntt/gta-iv-coop/releases/latest">Download</a>
    &middot;
    <a href="https://github.com/crmntt/gta-iv-coop/issues/new?labels=bug">Report a bug</a>
    &middot;
    <a href="https://github.com/crmntt/gta-iv-coop/issues/new?labels=enhancement">Request a feature</a>
  </p>
</div>

<!-- TABLE OF CONTENTS -->
<details>
  <summary>Table of contents</summary>
  <ol>
    <li>
      <a href="#about-the-project">About the project</a>
      <ul>
        <li><a href="#built-with">Built with</a></li>
      </ul>
    </li>
    <li>
      <a href="#getting-started">Getting started</a>
      <ul>
        <li><a href="#prerequisites">Prerequisites</a></li>
        <li><a href="#installation">Installation</a></li>
      </ul>
    </li>
    <li><a href="#usage">Usage</a></li>
    <li><a href="#building-from-source">Building from source</a></li>
    <li><a href="#roadmap">Roadmap</a></li>
    <li><a href="#contributing">Contributing</a></li>
    <li><a href="#license">License</a></li>
    <li><a href="#contact">Contact</a></li>
    <li><a href="#acknowledgments">Acknowledgments</a></li>
  </ol>
</details>

<!-- ABOUT THE PROJECT -->
## About the project

![Host and client in the same cutscene, voting to skip](docs/images/cutscene-vote.png)

GTA IV's own multiplayer has no story mode. This mod adds it: up to 16 players share one story, all playing as Niko.

**The host decides.** Only the host's game runs the mission scripts. Everyone else sees copies of the host's mission characters, cars, map markers and GPS route, and plays through each mission alongside the host.

What's shared:
* **Movement and cars:** other players move smoothly, about 100 ms behind. The driver's game controls the car's physics, and you can ride as a passenger.
* **The world:** traffic, pedestrians and police come from one player's game, so everyone sees the same street.
* **Combat:** enemies aim and fire at the player they're really attacking, react to hits and ragdoll the same way on every screen.
* **Missions:** mission text, dialogue, scripted camera scenes, the host's route and yellow markers. Objectives wait until every player is close by.
* **Cutscenes:** they play on every game at the same time, and skipping is a vote (everyone has to click).
* **Little things:** horn, radio station, phone calls, taking cover and crouching.
* **No pausing:** opening the pause menu doesn't stop the game for everyone else.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

### Built with

* [![C++][cpp-shield]][cpp-url] The mod itself, an ASI plugin built on [iv-sdk](https://github.com/zolika1351/iv-sdk)
* [![C#][csharp-shield]][csharp-url] The installer and the launcher (auto update)
* [![Bun][bun-shield]][bun-url] The room-code lobby server

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- GETTING STARTED -->
## Getting started

### Prerequisites

* **GTA IV: The Complete Edition on Steam.** The mod needs game version **1.0.8.0**. The installer downgrades a newer Steam copy for you and keeps a backup.
* **Windows 10 or 11.**
* **The same mod version for everyone in a game.** The launcher updates itself, so this normally takes care of itself.

### Installation

1. Download **GTAIVCoopSetup.exe** from the [latest release](https://github.com/crmntt/gta-iv-coop/releases/latest).
2. Run it and pick your GTA IV folder. It downgrades the game if needed, installs the mod and the launcher, and puts a **GTA IV Co-op** shortcut on your desktop.
3. Start the game from that shortcut. Each time you open the launcher it checks for a new version and installs it.

To uninstall, run the setup again and click **Restore original game**. It puts back every file it replaced.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- USAGE -->
## Usage

**From the launcher:**
* **Host a co-op game:** your story, and friends join you. The launcher shows your network address.
* **Join a friend:** type the host's IP address (like `192.168.1.20`) or a 6-digit room code.
* **Play solo:** the mod stays out of the way.

**Playing over the internet:** the host forwards **UDP port 27960** on their router to their PC and gives friends their public IP address. Room codes work over the internet only when a lobby server is set (`lobby=` in `GTAIVCoop.ini`); without one they work on your local network.

**In game:**

| Key / action | What it does |
| --- | --- |
| Phone **Menu → Co-op** | Host a game, join one with a room code, see the players, or leave |
| Dial **2667** (C-O-O-P) on the phone | Host a game and show a room code |
| Dial the **room code** on the phone | Join that game |
| Dial **53283** (L-E-A-V-E) on the phone | Leave, or stop hosting |
| **G** next to another player's car | Ride along as a passenger |
| **Click / Space** during a cutscene | Vote to skip it |
| **F10** | Show or hide the mod's status texts |
| **F9** | More detail in the status texts |
| **F11** | Reload `GTAIVCoop.ini` and restart networking |

**Saving:** only the host's story moves forward, and the host saves as normal. A client can't save while connected, so their own save stays clean.

Settings live in `GTAIVCoop.ini` in the game folder, which is created on first run. Some useful ones:
* `objective_radius`: how close everyone must be for an objective to count, in metres.
* `keep_running_when_paused`: whether the pause menu keeps the game running in co-op.
* `auto_update`: set it to 0 to turn off the launcher's updates.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- BUILDING -->
## Building from source

You need Visual Studio 2022 Build Tools with the C++ workload (v143, Win32). The launcher and setup build with the C# compiler that comes with Windows.

1. Clone the repo with its submodule:
   ```sh
   git clone --recursive https://github.com/crmntt/gta-iv-coop.git
   ```
2. Build the plugin, and optionally copy it into your game folder:
   ```powershell
   .\plugin\build.ps1 -Deploy "C:\path\to\Grand Theft Auto IV\GTAIV"
   ```
3. Build the launcher and the installer:
   ```powershell
   .\installer\build.ps1
   ```
4. To test on one PC, start a host and a client side by side:
   ```powershell
   .\tools\run-two.ps1 -Build
   ```

How everything works inside, and the test commands, are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- ROADMAP -->
## Roadmap

- [x] Free roam with smooth movement, on foot and in cars
- [x] Shared traffic, pedestrians, police and car damage
- [x] Host-run missions with shared mission characters, cars and markers
- [x] Objectives that wait for every player
- [x] Cutscenes in sync, with a skip vote
- [x] Mission dialogue, text and scripted camera scenes
- [x] Hosting and joining from the in-game phone, up to 16 players
- [x] Launcher with automatic updates
- [x] Host's GPS route and markers, horn, no-pause, real enemy targets, phone and cover
- [x] A Co-op menu on the in-game phone
- [x] A project website: https://crmntt.github.io/gta-iv-coop/
- [ ] Every story mission tested in co-op: see the [mission checklist](https://crmntt.github.io/gta-iv-coop/missions/) (4 of 91 done so far)
- [ ] NPC idle animations (drinking, smoking and so on)
- [ ] Controller buttons for the cutscene skip vote
- [ ] A public lobby, so room codes work over the internet without port forwarding

See the [open issues](https://github.com/crmntt/gta-iv-coop/issues) for known problems and ideas.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- CONTRIBUTING -->
## Contributing

Bug reports from real play sessions help the most. Please attach `GTAIVCoop.log` from the game folder, from both the host and the client if you can.

To contribute code:

1. Fork the project.
2. Create a branch (`git checkout -b feature/my-change`).
3. Commit your changes (`git commit -m "Add my change"`).
4. Push the branch (`git push origin feature/my-change`).
5. Open a pull request.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- LICENSE -->
## License

Distributed under the GNU General Public License v3.0, the same license as [iv-sdk](https://github.com/zolika1351/iv-sdk), which the mod is built on. See [LICENSE](LICENSE) for the full text.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- CONTACT -->
## Contact

Project link: [https://github.com/crmntt/gta-iv-coop](https://github.com/crmntt/gta-iv-coop)

Questions and ideas: [open an issue](https://github.com/crmntt/gta-iv-coop/issues).

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- ACKNOWLEDGMENTS -->
## Acknowledgments

* [iv-sdk](https://github.com/zolika1351/iv-sdk) by zolika1351: the game's classes and script natives
* ZolikaPatch by zolika1351: fixes for GTA IV on PC
* [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader): loads the mod into the game
* [GTA IV downgrade assets](https://github.com/gillian-guide/GTAIVFullDowngradeAssets) by Gillian: the 1.0.8.0 game files
* [Best-README-Template](https://github.com/othneildrew/Best-README-Template): this README's layout
* [Shields.io](https://shields.io): the badges

GTA IV is made by Rockstar Games. This is a fan mod and is not affiliated with or endorsed by Rockstar Games or Take-Two Interactive. You need your own copy of the game.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

<!-- MARKDOWN LINKS & IMAGES -->
[release-shield]: https://img.shields.io/github/v/release/crmntt/gta-iv-coop?style=for-the-badge
[release-url]: https://github.com/crmntt/gta-iv-coop/releases/latest
[downloads-shield]: https://img.shields.io/github/downloads/crmntt/gta-iv-coop/total?style=for-the-badge
[issues-shield]: https://img.shields.io/github/issues/crmntt/gta-iv-coop.svg?style=for-the-badge
[issues-url]: https://github.com/crmntt/gta-iv-coop/issues
[stars-shield]: https://img.shields.io/github/stars/crmntt/gta-iv-coop.svg?style=for-the-badge
[stars-url]: https://github.com/crmntt/gta-iv-coop/stargazers
[license-shield]: https://img.shields.io/github/license/crmntt/gta-iv-coop.svg?style=for-the-badge
[license-url]: https://github.com/crmntt/gta-iv-coop/blob/main/LICENSE
[cpp-shield]: https://img.shields.io/badge/C%2B%2B-00599C?style=for-the-badge&logo=cplusplus&logoColor=white
[cpp-url]: https://isocpp.org/
[csharp-shield]: https://img.shields.io/badge/C%23-512BD4?style=for-the-badge&logo=dotnet&logoColor=white
[csharp-url]: https://learn.microsoft.com/dotnet/csharp/
[bun-shield]: https://img.shields.io/badge/Bun-000000?style=for-the-badge&logo=bun&logoColor=white
[bun-url]: https://bun.sh/
