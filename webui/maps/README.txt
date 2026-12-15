Planet maps for design three (the GPU planets in webui/, and the pictures baked from them for
the app by tools/bake_planet_sprites.py)

Earth: NASA Blue Marble / Earth Observatory imagery (NASA images are public domain), in the copies
published with the three.js examples:
https://cdn.jsdelivr.net/gh/mrdoob/three.js@r160/examples/textures/planets/

  earth_atmos_2048.jpg     daytime colours
  earth_clouds_2048.png    cloud cover
  earth_lights_2048.png    city lights at night
  earth_specular_2048.jpg  where the water shines
  earth_normal_2048.jpg    mountain relief

Mars, the Moon, Mercury, Venus, the Sun, Uranus, Jupiter, Saturn: Solar System Scope textures (https://www.solarsystemscope.com/textures/),
based on NASA mission data, licensed CC BY 4.0 (https://creativecommons.org/licenses/by/4.0/), copied
from Wikimedia Commons (Solarsystemscope_texture_2k_<planet>.jpg):

  mars_2k.jpg  moon_2k.jpg  mercury_2k.jpg  sun_2k.jpg  uranus_2k.jpg
  jupiter_2k.jpg  (from solarsystemscope.com/textures/download/2k_jupiter.jpg)
  saturn_2k.jpg, saturn_ring_alpha_2k.png  (from solarsystemscope.com/textures/download/2k_saturn.jpg and
  2k_saturn_ring_alpha.png; baked for the app by tools/bake_saturn.py)
  venus_atmosphere_2k.jpg  (from solarsystemscope.com/textures/download/2k_venus_atmosphere.jpg; the cloud
  tops; baked by tools/bake_venus.py)
  neptune_2k.jpg  (Solarsystemscope_texture_2k_neptune.jpg from Wikimedia Commons, based on Voyager 2 data,
  with the Great Dark Spot; baked at 1024 x 512 by tools/bake_neptune.py. No true photo map of Neptune
  exists: JPL's own Neptune map is a painting, and Voyager 2 saw too little of the planet for one)

Pluto (the Purge page): NASA / Johns Hopkins University Applied Physics Laboratory / Southwest
Research Institute, New Horizons MVIC global colour mosaic, PIA11707
(https://www.jpl.nasa.gov/images/pia11707-pluto-color-map/), public domain:

  pluto_newhorizons_PIA11707.jpg  (jpegPIA11707.jpg, 5926 x 2963; its never-seen far south is filled
  in and it is baked by tools/bake_pluto.py)

Mercury (the Installers page): NASA / Johns Hopkins University Applied Physics Laboratory / Carnegie
Institution of Washington, MESSENGER global mosaic, PIA17230 (https://photojournal.jpl.nasa.gov/catalog/PIA17230),
public domain, from Wikimedia Commons (Mercury_global_map_2013-05-14_bright.png):

  mercury_messenger_PIA17230.png  (6132 x 3066 greyscale; tinted and baked at 1024 x 512 by
  tools/bake_mercury.py, replacing the Solar System Scope mercury_2k.jpg in the app)

Black hole (the Orbit page): NASA Goddard Space Flight Center / Jeremy Schnittman, Scientific
Visualization Studio item 13326 (https://svs.gsfc.nasa.gov/13326), public domain:

  nasa_black_hole_edge_on.jpg  (BH_Accretion_Disk_Sim_360_4k_Prores.00001_print.jpg; baked by
  tools/bake_blackhole.py)

Credits to show in the app (for example in Settings > About):
  "Earth imagery: NASA Visible Earth / Blue Marble."
  "Planet textures: Solar System Scope (solarsystemscope.com), CC BY 4.0."

The Moon (the Shutdown and Startup pages): NASA's Scientific Visualization Studio, CGI Moon Kit
(https://svs.gsfc.nasa.gov/4720), colour map from the Lunar Reconnaissance Orbiter Camera (LROC),
public domain:

  moon_lroc_cgimoonkit_4k.jpg  (lroc_color_poles_4k.tif, 4096 x 2048 with the poles filled in, saved as
  a quality-95 JPEG; baked at 2048 x 1024 by tools/bake_moon.py, replacing the Solar System Scope
  moon_2k.jpg in the app)

Jupiter's moons and Iapetus (Orbit 2.0's Insights pages and Move): NASA / JPL / USGS, from the JPL
Solar System Simulator's map pages (https://maps.jpl.nasa.gov/tmaps/jupiter.html and saturn.html),
Voyager, Galileo and Cassini mosaics in simple cylindrical projection, 1440 x 720, public domain.
Baked at 1024 x 512 by tools/bake_moons.py (greyscale ones tinted; Io's black unmapped corners filled):

  io_voyager_galileo_jpl.jpg        (jup1vuu2.jpg)  Io        - Crashes
  europa_voyager_galileo_jpl.jpg    (jup2vuu2.jpg)  Europa    - Boot
  ganymede_voyager_galileo_jpl.jpg  (jup3vuu2.jpg)  Ganymede  - Privacy
  callisto_voyager_galileo_jpl.jpg  (jup4vuu2.jpg)  Callisto  - Health
  iapetus_voyager_cassini_jpl.jpg   (sat8vuu2.jpg)  Iapetus   - Move
