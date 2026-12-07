|Release| |Platform| |Game| |SourceMod| |shavit|

|Last Commit| |Dear ImGui| |MinHook|

.. |Release| image:: https://img.shields.io/github/v/release/Aren-19/css-mmr?include_prereleases&label=release
    :target: https://github.com/Aren-19/css-mmr/releases
    :alt: Latest Release
.. |Platform| image:: https://img.shields.io/badge/platform-Windows%20x64-0078D6
    :alt: Platform
.. |Game| image:: https://img.shields.io/badge/game-Counter--Strike%3A%20Source-F7A21B
    :target: https://store.steampowered.com/app/240/
    :alt: Counter-Strike: Source
.. |SourceMod| image:: https://img.shields.io/badge/SourceMod-1.13-2F6CB5
    :target: https://www.sourcemod.net/
    :alt: SourceMod
.. |shavit| image:: https://img.shields.io/badge/shavit%20bhoptimer-4.0.1-4D9EFF
    :target: https://github.com/shavitush/bhoptimer
    :alt: shavit bhoptimer
.. |Last Commit| image:: https://img.shields.io/github/last-commit/Aren-19/css-mmr
    :target: https://github.com/Aren-19/css-mmr/commits
    :alt: Last Commit
.. |Dear ImGui| image:: https://img.shields.io/badge/UI-Dear%20ImGui-5B5B5B
    :target: https://github.com/ocornut/imgui
    :alt: Dear ImGui
.. |MinHook| image:: https://img.shields.io/badge/hooks-MinHook-5B5B5B
    :target: https://github.com/TsudaKageyu/minhook
    :alt: MinHook

|

.. image:: docs/images/mmr_logo.svg
    :alt: MMR1R Logo

=====
MMR1R
=====

MMR1R is a movement recorder for Counter-Strike: Source bhop on the `shavit timer <https://github.com/shavitush/bhoptimer>`__. It records every command you send, lets you build a run out of checkpoint segments, and plays the finished run back command for command. A small SourceMod plugin, ``mmr_segments``, tells it exactly which command each checkpoint save and teleport landed on, which is what keeps a segmented replay from drifting:

.. image:: docs/images/how_it_works.svg
    :alt: How MMR1R and mmr_segments work together

Once it is running on your own server, you can use it for:

* recording a run and replaying it exactly
* segmented runs built with shavit's own checkpoint menu, kept as a tree of branches
* TAS runs at a slowed timescale (0.1x to 1x, changeable mid-run) that replay at normal speed
* ending a take at the finish line, so the ``!r`` back to the start doesn't land in the run
* on servers without the plugin, walking you onto a run's exact start before it plays
* a library of saved runs, with the map, tickrate, length and date of each
* input assists: a strafe optimizer, null binds and auto sync
* a key display and a HUD that can be hidden completely for recording video

MMR1R is made for a server you host yourself, on the same PC you play on. See `Safety`_ before you use it.

-----------------
How to use MMR1R
-----------------

Everything below is also in the ``README.txt`` that comes with each release.

Install the server plugin by copying ``mmr_segments.smx`` into your server's plugins folder, then load it from the server console:

.. code:: text

    Counter-Strike Source\cstrike\addons\sourcemod\plugins\mmr_segments.smx

    sm plugins load mmr_segments

If your server is ``srcds_win64.exe`` on Windows, run ``server/srcds_timer.ps1`` every time it starts (see `Server timing on Windows`_). Without it, replays on maps with timed boosters can desync.

.. code:: text

    powershell -NoProfile -ExecutionPolicy Bypass -File srcds_timer.ps1

Start the game with VAC off by adding this to its Steam launch options:

.. code:: text

    -insecure

Join your server and inject ``MMR1R.dll`` into ``cstrike_win64.exe`` with any DLL injector. Two short beeps mean it loaded. Press ``HOME`` for the menu.

Default keys (all of them can be rebound under Settings > Binds):

+------------+------------------------------------------------------+
| Key        | Action                                               |
+============+======================================================+
| ``HOME``   | open / close the menu                                |
+------------+------------------------------------------------------+
| ``INSERT`` | show / hide the HUD                                  |
+------------+------------------------------------------------------+
| ``F1``     | start a new recording, from the start zone           |
+------------+------------------------------------------------------+
| ``F2``     | stop recording or playback                           |
+------------+------------------------------------------------------+
| ``F3``     | save the recording as a new run in the Library       |
+------------+------------------------------------------------------+
| ``F5``     | overwrite the run you saved or loaded last           |
+------------+------------------------------------------------------+
| ``F4``     | play the active run, from the start zone             |
+------------+------------------------------------------------------+
| ``F9``     | load the run selected in the Library                 |
+------------+------------------------------------------------------+
| ``END``    | unload MMR1R                                         |
+------------+------------------------------------------------------+

The F-keys do nothing while chat or the console is open. "Walk To Start + Align Only" is unbound by default: it walks you onto the run's start and turns the camera, without playing (see `Walk to start`_).

A typical segmented run:

.. code:: text

    F1                 restart to the start zone and begin recording
    (shavit menu)      save checkpoints, teleport back, retry -- as you normally would
    (finish the map)   the take ends at the finish line
    F3                 save it to the Library
    F4                 watch it play back

For a TAS run, slow down with shavit's timescale (``!tas``, ``!timescale``) whenever you like. The recording replays at normal speed. Set your timescale back to 1 before you press Play: MMR1R does not change it for you.

------------
Dependencies
------------

* Counter-Strike: Source, the current 64-bit version (``cstrike_win64.exe``)
* A server you host yourself, run from the same Counter-Strike Source folder as your game: a listen server, or ``srcds_win64.exe`` started from the game folder
* `SourceMod <https://www.sourcemod.net/>`__ 1.13 on that server
* `shavit bhoptimer <https://github.com/shavitush/bhoptimer>`__ 4.0.1 on that server

* On a Windows ``srcds_win64.exe`` server: ``server/srcds_timer.ps1``, run each time the server starts

On other SourceMod or shavit versions, compile ``plugin/mmr_segments.sp`` yourself.

---------------
Where to get it
---------------

Download the latest pack from the `Releases <https://github.com/Aren-19/css-mmr/releases>`__ page. It contains ``MMR1R.dll``, the plugin and its source, and an install guide.

To build the DLL from source you need Visual Studio 2026 with the C++ desktop workload:

.. code:: bash

    git clone https://github.com/Aren-19/css-mmr.git
    cd css-mmr
    msbuild MMR1R/MMR1R.vcxproj /p:Configuration=Release /p:Platform=x64

To compile the plugin, put ``mmr_segments.sp`` in your SourceMod ``scripting`` folder and run:

.. code:: bash

    spcomp mmr_segments.sp

-------------
Documentation
-------------

The install guide in each release covers installing, every key, how each mode works, and where your files go. How the recorder, the plugin and the file format work is written up in comments in the source: start with ``MMR1R/MovementRecorder.h`` and the top of ``plugin/mmr_segments.sp``.

------------
How it works
------------

MMR1R records on the client, but only the server knows exactly which of your commands a shavit action happened between. ``mmr_segments`` writes one line per action to ``cstrike/addons/sourcemod/data/mmr/events.txt``, in the form ``<client> <kind> <afterCmd> <index> <flag>``, and MMR1R splits the recording at ``afterCmd``.

+-------------+----------------------------------------------+------------------------------------------+
| Line        | Written when                                 | What MMR1R does with it                  |
+=============+==============================================+==========================================+
| ``save``    | shavit saves a checkpoint                    | closes the current segment into a node   |
+-------------+----------------------------------------------+------------------------------------------+
| ``tele``    | you teleport to a checkpoint                 | drops the attempt, continues from there  |
+-------------+----------------------------------------------+------------------------------------------+
| ``del``     | a checkpoint is deleted, or all are cleared  | keeps its copy of the checkpoint list    |
|             |                                              | matching shavit's                        |
+-------------+----------------------------------------------+------------------------------------------+
| ``restart`` | the timer restarts (``!r``)                  | drops the attempt, or ends the take if   |
|             |                                              | the run was already finished             |
+-------------+----------------------------------------------+------------------------------------------+
| ``frz``     | a slowed timescale freezes commands          | marks them so the replay skips them      |
+-------------+----------------------------------------------+------------------------------------------+
| ``finish``  | the timer finishes the run                   | ends the take at the finish line         |
+-------------+----------------------------------------------+------------------------------------------+
| ``start``   | a recording or replay starts                 | confirms the restart to the start zone   |
+-------------+----------------------------------------------+------------------------------------------+

In the other direction, MMR1R marks the first command of a recording (impulse ``237``) or a replay (``238``), and the first command after either stops (``239``). The plugin restarts you before it simulates a start command, so frame 0 of a recording and of every replay of it is the same state, and it zeroes the impulse so the game never sees it.

Without the plugin, untick "Server has mmr_segments.smx" in the Controls tab. MMR1R then works out checkpoint boundaries from what the server sends back. That is right most of the time but not always, and slowed-timescale takes can't be replayed.

^^^^^^^^^^^^^
Walk to start
^^^^^^^^^^^^^

A replay only lines up if it starts in exactly the state the recording did. With the plugin, the restart takes care of that. Without it, Play walks you onto the run's recorded start first, down to its exact x and y, and the run starts from there:

1. ``!r``. If an earlier ``!ss`` already holds the start, you land right on it and the run starts.
2. Otherwise MMR1R walks you there with W taps, turning your view to steer. The first tap shows how the server moves you (its acceleration, friction and your max speed); longer taps get you close; then three single taps that a simulation of CS:S movement says land on the exact spot. It checks where the server put you and plans again if it missed.
3. If the recording started 1u above the floor, where shavit's restart puts you, MMR1R runs ``!ss`` on the spot and ``!r``. From then on every attempt is just ``!r``.
4. The camera turns to the run's first angle and the run plays.

Every walking command is either W held or no key, the same value your own W sends, because many servers throw away any other movement. Pressing a movement key, jump, duck, Stop or Play again calls the walk off. The settings are in the Settings tab, next to the start circle and trail.

^^^^^^^^^^^^^^^^^^^^^^^^
Server timing on Windows
^^^^^^^^^^^^^^^^^^^^^^^^

A replay sends the same commands in the same order, but map events run on the server's clock: a booster that sets your gravity when you leave it and resets it 0.5 s later is timed in server frames, not in your commands. A server that runs exactly one frame per tick runs one of your commands per frame, so those events land on the same command every time.

``srcds`` asks Windows for a 1 ms timer to do that. Windows 11 ignores the request once the server's window is hidden or covered, for example by the game, and the server falls back to the 15.6 ms system timer. At 100 tick it then runs some frames with one of your commands and some with two, in a different pattern every time, and runs through timed boosters desync even though every input matches.

``server/srcds_timer.ps1`` tells Windows to always honour the server's timer request. It needs no admin rights, changes nothing on the system, and lasts until the server exits, so run it from your start script each time. Linux servers aren't affected.

^^^^^^^^^^^^^^^^^^^^^
Files MMR1R touches
^^^^^^^^^^^^^^^^^^^^^

* ``%LOCALAPPDATA%\MMR1\library``: saved runs (``.bin``, with a ``.meta`` file beside each)
* ``%LOCALAPPDATA%\MMR1\configs``: saved settings profiles
* ``%LOCALAPPDATA%\MMR1\walk.log``: what the last walk to the start did, a line per command (overwritten by each walk)
* ``imgui.ini`` in the game folder: the menu's position
* ``cstrike/addons/sourcemod/data/mmr/events.txt``: written by the plugin, read by MMR1R, and started fresh each time the plugin loads

MMR1R never connects to the internet and sends nothing anywhere.

------
Safety
------

* Only use MMR1R with ``-insecure`` and on your own server. Injecting a DLL into a game with VAC on can get your account banned.
* Don't use it on other people's servers. Recorded runs and input assists are not allowed on public timer servers.

------------
Getting Help
------------

Check the `issues <https://github.com/Aren-19/css-mmr/issues>`__ to see whether your question has already been answered. If not, open a new issue with your game version, your SourceMod and shavit versions, and what happened.

------------
Contributing
------------

Bug reports and pull requests are welcome. Any change to how the plugin relays events has to match on both sides: ``plugin/mmr_segments.sp`` and the event reader in ``MMR1R/main.cpp``.

----------------------
License & Third-Party
----------------------

No license has been chosen for MMR1R's own code yet.

MMR1R includes `Dear ImGui <https://github.com/ocornut/imgui>`__ (MIT License, Copyright (c) 2014-2026 Omar Cornut) and `MinHook <https://github.com/TsudaKageyu/minhook>`__ (BSD 2-Clause License, Copyright (C) 2009-2017 Tsuda Kageyu, with the Hacker Disassembler Engine, Copyright (c) 2008-2009 Vyacheslav Patkov). Their full notices are in `THIRD_PARTY_NOTICES.txt <THIRD_PARTY_NOTICES.txt>`__.
