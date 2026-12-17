# Changelog

Newest first. When this file changed since the last release, the next release's notes start with the top section,
and the notes post to the Discord's #releases channel: add a section at the top in the push you want announced.
The version: VERSION (major.minor) and the commits since VERSION changed, so the commit that bumps VERSION is .0.

## v0.2.10

### Frame Home
- Floating windows stay where you put them in your home: they're fixed in the world, not to you, and come along
  when you walk, turn or teleport. Layouts remember every window. Windows can be made up to 6× bigger.
- App spots: bring a window near a spot and it glides onto it, turned and sized to fit.
- A game's theater screen hangs in the home: it doesn't follow you or lag behind, keeps its curve, and the home dims
  around it as SteamVR's own does (by SteamVR's theater brightness setting).
- Settings › Moving around › **Game controls**: how the sticks switch between a 2D game and walking you.
  - Look (the default): look at the game's screen to play it, look away to walk.
  - Click + look: click both sticks in while looking at the game to play it; looking away walks.
  - Click: click both sticks to play, and again to walk.
  - Off: the sticks walk you and the game gets them too.
- While a 2D game has the controllers, the sticks don't walk you, and the game gets nothing while you walk.
- Click both sticks in at once to give the controllers to whatever window you're looking at (from the front, not its
  back); looking at nothing gives them back to walking. One short buzz, only when it switched.
- **Walls hide windows** (Settings, experimental, off by default): walls and furniture in front of a floating window
  hide that part of it, as if it were really there.
- The teleport arc is smoother, and its landing ring, the seat markers and the arrows are restyled. Seat markers are
  smaller, and fade away after 10 s of standing among them.
- Fixed: SteamVR's Aurora showed instead of your home while a 2D game was open, from a few seconds after you stood
  still until SteamVR restarted.
- Starting or restarting SteamVR shows black until your home is ready, never a flash of Aurora.
- Fewer hitches while Steam downloads, installs or updates games: Steam's background work runs behind VR, and big
  disk writes go out in smaller pieces.
- Uninstall: open **Frame Home** in the app menu and choose Uninstall, run `Uninstall Frame Home.bat` on Windows, or
  `manage.sh` on the headset. It asks whether to keep your environments.
- The Environments panel can hand the view back to SteamVR's Aurora or Image Reprojection, and back to your home.
- Fixed: Quiet Dome's right eye was distorted.
- Fixed: black gaps in the floor and at the horizon on the Steam Frame.

### Frame Studio
- Installers: `setup.exe` on Windows, `setup.sh` on Linux and a `.dmg` on macOS, each with an uninstaller.
- On Linux, Studio runs on Wayland as well as X11 (`FRAME_STUDIO_X11=1` forces X11).

## v0.2.3

### Frame Studio and Frame Home
- Properties is laid out as Blender's: its tabs down the left (Tool, Scene, Navmesh, Object, Physics, Data, Output),
  panels that fold, a search field, and pick-one choices as joined buttons. Bundle and Headset are panels of Output,
  trimming is in Scene, an object's collision is in Physics. Window › Theme › Blender gives Blender's own colours.
- Draw Navmesh: click corners on the floor (each at the height you click) and close the shape: it's a new piece of
  the navmesh. Backspace takes a point back, Esc stops.
- Homes whose makers set up collision (Meta's older homes such as Vista and Del Mar) are walked on that collision:
  anything drawn without collision (a vase, leaves, a lamp) is walked through. Untick **Use Meta's floor** in the Navmesh
  tab to remove their floor and invisible walls and walk on the meshes instead; it's saved with the home.
- Grass, ferns, flowers and bushes are never floor: you walk through them up to 1 m tall, and taller ones block.
  Meshes named as ground, terrain or floor are always floor, even with see-through edges.
- Auto-generate Navmesh first labels everything that's grass Walk through (as you'd set it by hand), so the navmesh
  it makes leaves grass out. A home with a navmesh of Meta's (its own navmesh mesh, else Meta's floor) uses it first,
  and Use Meta's Navmesh goes back to it from yours. Edit Navmesh goes straight into editing its corners.
- Grass is found by its look too, whatever it's named: low, upright, cut-out pieces with a leafy green texture (or a
  bed of small ones, like flowers) are walked through and listed under Plants. A mesh named both as a plant and as
  ground ("gardenPath_leaves") is what its shape says: leaves standing up, or ground lying flat; a flat lawn named
  grass is floor.
- The navmesh (where you walk) is in the Outliner's World list (the Navmesh group), with one switch to show it. Tab on it makes it
  pieces you edit (one per area you can walk apart), Add Navmesh adds a new square, and any mesh surface can be given
  the Navmesh role. A home with pieces is walked on them alone, exactly on their faces.
- Delete Navmesh (X or Delete on it, the group's right-click, the World menu or the Navmesh tab) deletes it: nothing is
  walkable and it isn't made again by itself, only by Auto-generate or Add Navmesh. Deleting its last piece does the
  same.
- Edit mode (Tab) for the navmesh's pieces and every mesh surface, Meta's collision meshes too: click, Shift+click or drag a box
  to select corners, move, turn or scale them with the gizmo, X deletes, F makes a face, E extrudes, M merges, L
  selects a whole piece. Boxes, balls and capsules can be converted to meshes to edit them.
- The World list shows every item (it used to stop at 300 a group). Ctrl+click or Shift+click selects several to
  move or delete together, and a group's right-click has Select All and Delete All.
- Steps and ledges you walk up show in pink on the navmesh (World layer, **Steps & ledges**).
- A home with no spawn point gets one on open, level floor facing the widest view. **Find a Good Spot** and **Face the
  Best View** do the same for any spawn, and the spawn is drawn as a standing figure with what it sees first.
- Standing up from a seat always puts you on floor you can walk on.
- Draw Seats: press and drag the way the seat should face; Ctrl+drag (Cmd+drag on a Mac) a line for a row of seats.
- Draw Floor has shapes (Q cycles them): Round, Square, Rectangle and Polygon. The brush reaches the ground under
  plants. Draw Wall straightens nearly straight lines and carries each end on to what you drew it up to.
- V walks round the home as on the headset (W A S D, Shift runs); V or Esc goes back.
- **Take from View** (F12) frames the environment's picture over the 3D view; Enter takes it.
- **File › Save** always saves into My Environments, named after the environment. **File › Export...** (Ctrl+E)
  writes a copy anywhere and replaces Save As.
- **File › Export for Blender** writes the environment as a .glb, and its navmesh, colliders, spawns and seats as
  a second .glb beside it.
- Ctrl+click or Shift+click selects more than one object, in the view and in the Outliner.
- **View › Copy Camera Position** copies where the view is, to paste with a screenshot when reporting a spot.
- Fixed: palm trees and other things with more than one material drew with only the first one.
- Fixed: black spots on Del Mar's see-through floors.
- Fixed: Vista's sun drew as a black square.
- When the graphics driver can't start Vulkan, Studio says why in plain words instead of an error number.

## v0.2.2

### Frame Studio and Frame Home
- New: video screens. File › Import › Video or Moving Picture puts an MP4, MOV, WebM, MKV, AVI, WMV or GIF on a screen
  on the wall you're looking at (or standing in front of you), playing on a loop with its sound. Move, turn, scale,
  hide or delete it like anything else. Each screen has an audio area: walk into it and the sound slowly comes up,
  walk away and it fades out (Full sound within / Silent beyond in the Video section; the view shows both as rings
  round it). A GIF or any clip can be given a sound file to play with it (Add a Sound).
- Draw Floor works like the auto floor: drag over any surface to paint walkable floor onto it, Shift+drag to erase
  floor, without selecting anything first. Painted floor stays on furniture, slopes and small patches, and you can paint
  past a floor's edge over a gap or open air to carry it on at its own level; what you paint is saved with the home and
  kept when the area is made again. Clear Painted Floor takes it all back.
- Draw Wall and Draw Seats (press B again to switch): drag a line on the floor for an invisible wall along it (its
  height adjustable), click a cushion for a seat facing you, or drag along a sofa or bench for a row of seats.
- Trimming is 1.5–3× faster, and takes out more: stray triangles sealed inside things (glimpsed only at their outline),
  and the parts of see-through and cut-out things that are always behind something solid. Homes look the same from
  everywhere you can stand.
- Opening another environment leaves nothing of the last one's trimming behind (Put Back, the red view).
- Standing up from a seat puts you somewhere you can stand: in front when there's room, else beside it (round a coffee
  table, not on it), behind last. New seats find their spot themselves; a seat's Find a Spot button finds it again.
- Draw mode draws, Arrange mode moves: nothing can be moved, turned or scaled while drawing (the gizmo and the panel's
  fields wait for Arrange). The Draw button and its tooltip say what it draws (Floor, Wall or Seats).
- Eye-tracked foveation stays at your setting in a home that runs smoothly: the edges only get coarser when frames are
  really being missed, at most a level past your setting, and they don't pump sharper and blurrier every few seconds.
  A blink no longer makes the sharp spot jump to the middle of view.
- Fixed: two Frame Studio windows open at once could both close when the mouse went over the other one.
- Environments with video screens or painted floor need this Frame Home or newer (an older one says so).

## v0.2.1

### Frame Studio and Frame Home
- The walkable area's edge is smooth all the way round: no more square chunks of floor sticking out past it beside
  furniture and walls, and no knobs of floor poking into gaps too narrow to stand in (under a sofa, between slats).
  Walking along furniture and walls judders and sticks less.
- New: World › Trim What Can't Be Seen. It takes out every part of the home nobody can see from anywhere they can walk,
  sit or teleport to: the backs of walls, under floors, the insides of things, a second copy of a surface drawn in the
  same place, and stray triangles that only ever showed where another surface covers the same spot. It also stops
  drawing the back of anything only ever seen from the front, and rebuilds flat areas with fewer triangles where
  nothing would look different. Homes lose 2–30% of their triangles and look the same from everywhere you can stand. Thin things far off, like branches and
  rails, are kept. The trim shows up right away; Put Back undoes it. It takes a minute or two.
- Show what was trimmed (in the World panel, and Viewport Shading) draws what the trim took out in red. None of it
  shows from where you can stand: fly behind walls, under floors or outside to see it.
- Saving trims the file the same way (World › Trim when saving, on by default; autosaved versions aren't trimmed).
  The home open in Studio stays untrimmed unless you pressed Trim. `fenv-tool pack`, `convert` and `upgrade` trim
  only with `--trim`.
- A trimmed home needs this Frame Home (it draws one side of the trimmed meshes). Homes saved untrimmed open in older
  Frame Homes as before.
- Frame Home: each environment's picture says which version made it ("Made with v0.2.3"), and "Untested on this
  version" when that isn't the Frame Home you have. One this Frame Home can't open says "Needs a newer Frame Home".
  Frame Home knows its own version from the installer (version.txt), and fenv-tool stamps the environments it writes.
- Frame Home: an Import card on the Environments page lists the environments in Downloads, on the desktop and on USB
  drives (.fenv, .fbundle and home APKs). Tap one to copy it in; ones already there are marked.

## v0.2.0

### Frame Studio
- Gaussian splats: open or add 3DGS captures (.ply, .splat, .spz from Polycam, Luma, Scaniverse, Postshot...) as splat objects: listed in the Outliner, picked in the view, moved, rotated and scaled with the gizmo (undoable), hidden or deleted, with a headset budget in Properties (over 400,000 may need Half frame rate; over a million is asked about on Save and Send). Saved into the .fenv as .spz files.
- Newer .spz splat files (version 4, the kind Niantic's current spz tools save) open too.
- A saved environment records which Frame Studio made it, shown in Properties > Environment, on the start screen and by fenv-tool info.
- The version is shown at the bottom left (and in the Help menu), the same number as the release.
- Properties tabs are labelled: each shows its icon and name across the top, the open one underlined.
- The open tab of an area (Properties, Outliner) and the open workspace are underlined, so you can tell which is which.
- Buttons in the World, Environment, Bundle and Headset tabs sit in rows at their own size, as in the Object tab,
  instead of stretching across the panel.
- Moving things: click to select, then drag the selected item to move it. Clicking something no longer nudges it
  (or a large mesh behind it) when the mouse moves a little.
- Outliner folders have colours, one for each level of nesting, instead of plain grey.
- Removed "Stop at Meta's invisible walls" from the World tab.
- Help › Join the Discord, and a Discord button on the start screen: https://discord.gg/yJDn59ErgK
- New app icon (a roof over a headset) on Windows, macOS and Linux.
- Opens STL (3D printing, CAD) and PLY (scans, photogrammetry) models, alongside glTF, FBX and OBJ.
- PLY meshes show their own vertex colours (with see-through alpha when the file has it), in Studio and on the
  headset. glTF models' vertex colours show too. Models without colours look the same as before.
- Environment tab › Sky: pick a 360° panorama (.hdr, .jpg or .png, twice as wide as it is tall) to use as the sky
  instead of the home's own. Remove puts the home's sky back. It's saved in the .fenv, so Frame Home shows it as it is.
- Pictures can also be TGA, GIF (its first frame) and PSD (the flattened image).
- Meta homes look right in more places (Studio and Frame Home):
  - Textures stored uncompressed (8-bit or half-float) load properly. They came out as streaky noise or pixelated
    (Focused) or black (Horror's lanterns and bats).
  - A vista's meshes whose shaders ship in its footprint draw when the footprint is in the same folder (Horror's
    front garden, a Calming boulder).
  - Meshes with no material in the scene use the one they were exported with (Horror's sky and candle flame,
    Oceanarium's light rays and surface waves).
  - Vista (Cascadia)'s floors are matte again instead of mirror-like: its reflection map keeps the blurred levels Meta
    made for rough surfaces. Convert an environment made from it before this again to get the fix.
  - Things placed inside another placed group sit where they belong (Haven2025's teleport spots by each seat were
    all in the middle of the room).
- Environments can say which newer features they need; a Frame Studio or Frame Home too old for one says so instead of
  showing it wrong.
- Fixed a crash in the Bundle tab: taking an environment out of a bundle (✕) could close Frame Studio, because its
  picture was freed while it was still being drawn.
- Opening an environment that already has a saved walkable area no longer marks it as changed: the area is shown
  exactly as saved until you edit something, so just opening and closing it doesn't ask you to save.
- Dragging the gizmo can no longer leave an object, a splat or a world item broken (gone from view) when the gizmo
  gives a bad result for a moment, such as a rotate ring dragged edge-on.
- Placed surfaces far from the middle of the world join up as reliably as ones near it.
- Updates are checked before they're installed: a download that was cut off, damaged or not the real file is refused
  and nothing is changed. The files an update sets aside are cleaned up even when the old copy was still running.
- An environment named "." or ".." (typed, or in a .fenv someone sent) could make the 5-minute auto-save delete
  environments in My Environments. Names like that, and Windows device names (CON, NUL...), are now changed into
  safe file names.
- Saving an environment opened from inside a bundle saves it into My Environments; before, Save wrote into a scratch
  copy that was emptied the next time a bundle member was opened.
- Object edits are found again when the environment's name, or your Windows user name, has letters like é or ü
  (they were silently missing, and saving then dropped them), and the edits file is written whole or not at all.
- An environment whose splat placement or a carried-over setting became "infinity" or "not a number" could never be
  opened again after saving: those values are now saved as safe ones. Typing such a number into a Location, Rotation
  or Scale field leaves the value as it was.
- Saving a bundle over an existing one no longer loses both when the old file can't be replaced, and a bundle can't
  be saved over one of its own environments.
- A bundle with many environments no longer leaves the 3D view blank after a resize.
- Running out of memory opening a huge model, or saving a huge home, shows a message instead of closing Frame Studio.
- An OBJ model whose .mtl file is missing opens (without its materials) instead of not at all.
- Damaged or hostile files are handled safely: .spz files that unpack to gigabytes, PLY files with impossible
  counts or indices, glTF files with a broken index count, oversized pictures in a .fenv or bundle.
- No more freeze after an edit: the walkable area is worked out in the background after you move, delete or undo
  something. Big homes used to stop the window for up to 1.5 seconds each time (Hand Tutorial 4).
- The 3D view follows the mouse a frame sooner: orbiting, panning, flying and gizmo drags show in the same frame,
  instead of one refresh behind the rest of the window.
- Frames come at an even pace. On Windows they're timed to the display's refreshes, which cuts the wait between
  your input and the screen.
- Selecting a big mesh no longer holds up a frame for as long (its outline builds about twice as fast).
- The Bundle tab costs a third as much time per frame.
- Two Frame Studio windows can no longer install an update at the same time (the second says another is installing
  it), and an update cut off halfway, by a crash or a power cut, is finished or undone the next time Frame Studio
  starts instead of leaving a mix of old and new files.
- Closing an environment in the same moment the 3D view is resized no longer shows a frame of garbage in the view.
- An update stopped at the worst moment (a crash or power cut while Frame Studio swaps in the new program) can no
  longer leave no program to start: the old program is replaced by the new one in a single step.
- On Windows, homes, models and environments in folders over 260 characters deep open, import and save (where
  Windows' long paths setting is on).
- With letters like é or ü in your Windows user name, compiled shaders are now kept between runs instead of being
  compiled again every time Frame Studio starts.
- glTF models whose index data doesn't start on an even byte are read safely.
- Copy and paste: Ctrl+C, Ctrl+X (cut), Ctrl+V and Ctrl+D (duplicate), also in the Edit menu and the right-click
  menus, for objects, splat objects, spawns, seats, teleport hotspots, surfaces, invisible walls and gravity zones.
  Paste puts the copy where the view is looking (at the same height over the floor), or right beside the original if
  you're looking at it; Duplicate always puts it beside. It works across environments opened in the same Frame Studio,
  and world items also paste into another Frame Studio window. One Ctrl+Z undoes it. Shortcuts do nothing while
  you're typing in a text box.
- A new seat's "stand up here" spot is now in front of it (the way its arrow points) instead of behind it.

### Frame Home
- Sitting down turns you to face the way the seat faces (its arrow in Frame Studio), wherever you were looking when
  you pointed at it or teleported onto it. Before, you kept facing the way you were, so you could end up sitting
  sideways or backwards.
- Gaussian splats: environments with splat captures draw them (sorted back to front as you move, both eyes in one pass); a .fenv that has splats needs this Frame Home (older ones refuse it rather than show it without them). The Environments panel shows which Frame Studio made each environment.
- The Debug page scrolls (mouse wheel and drag).
- Settings shows Frame Home's version at the bottom.
- The dashboard tab has the new icon.
- An environment made by a newer Frame Studio says "Needs a newer Frame Home" on its card.
- Smoother movement at any frame rate: walking and turning step by exactly one display frame's time per frame, so the
  speed no longer wobbles with the frame timing.
- Half frame rate: frames are timed to the display (every other refresh, not a loose sleep), the frame shown twice is
  turned on with your smooth turn instead of standing still, and while you walk, turn, dash or blink every frame is
  drawn (when the home is light enough for that).
- A frame that comes late, or is shown twice, follows your smooth turning and (approximately) your walking, instead of
  lagging behind for a refresh.
- Blink teleports fade to black and back in the system environment (they were an unfaded freeze, then a jump).
- Teleporting near chairs and stools goes where you aim: the arc takes a seat only when it comes down onto it, not when
  it passes a stool on the way or lands beside a desk (Haven2025 kept sitting you in the desk chair). Every spot of
  Haven2025's floor can be teleported to.
- Sitting down no longer throws you straight back out: the stick has to come back to the middle before pushing it
  stands you up.
- While a game is on screen the home stops completely (no drawing, no sound, nothing read from the controllers), so
  the GPU and CPU are all the game's. It keeps going while a game loads, and is back the moment the game closes.
- The Hand Tutorial homes draw faster: their hundreds of look-alike plants (see-through ones too) and other matching
  parts are drawn together instead of one at a time. They look exactly the same. Hand Tutorial 7 takes about 20% less
  GPU time a frame, the other Hand Tutorials 4 to 9% less.
- Updates are checked before they're installed: the downloaded installer must match the SHA-256 the release lists, so
  a download cut short or damaged (or one the release lists no SHA-256 for) is never installed, and a failed update no longer says
  "Frame Home is updated" the next time the panel starts. The installer is removed from the headset once unpacked.
- Installing never leaves new Frame Home programs beside an old compositor layer: everything is copied first, and a
  full disk changes nothing. Installing from a computer reports an environment that didn't copy, and doesn't make a
  missing one the environment shown.
- A damaged environment file can no longer hang or crash Frame Home while loading: walls and floors with absurd or
  broken coordinates, shaders with types that contain themselves, texture data shorter than it claims and settings
  that aren't numbers are caught, and a loader that runs out of memory fails that home instead of closing Frame Home.
- The system environment: no more single-frame flashes of Aurora (or of the home over passthrough) from a clock race
  in the compositor layer, a frame carried on during a fast dash no longer swings sideways, and the layer refuses a
  damaged hand-over instead of crashing the compositor.
- A tracking glitch that reports a broken (not-a-number) head pose is skipped for that frame instead of being fed to
  walking and collisions.
- The system environment, while the home changes size (a resolution or foveation setting): the compositor no longer
  shows a frame turned to the wrong angle (or half of one frame's angle and half of the next), and no longer redraws
  with pictures it had already let go of. An older Frame Home with this compositor layer, or the other way round,
  still works.
- A home with damaged shaders leaves out the parts that use them (and says so) instead of handing broken code to the
  graphics driver. The check takes about 5 ms for all 172 of Haven's shaders.
- A home shown for more than 30 days is no longer deleted from the cache while it's on screen when another home is
  opened (Frame Home and Frame Studio): a home still in use anywhere is skipped.
- Lower latency in the system environment: the head pose is read again just before each frame goes to the GPU (after
  its drawing commands are made and the frame before is finished), so what you see is up to a millisecond or more
  newer, and several milliseconds newer when the GPU is busy.
- Desert Terrace and other homes with cut-out foliage draw it a little faster (about 2% less GPU time in Desert
  Terrace): the leaves' second pass tests depth before shading. They look exactly the same.
- The system environment: each frame Frame Home draws is now handed over to the compositor properly before the
  compositor reads it (Vulkan's hand-over between programs), so a GPU driver that keeps image data in caches or
  compressed can't show a stale or garbled frame. It costs no measurable GPU time, and an older Frame Home with this
  compositor layer, or the other way round, still works.
- With foveation, the pass that smooths the low-detail edges now waits until its picture is ready to be drawn into
  (a missing GPU wait that could, in principle, leave stray pixels).
