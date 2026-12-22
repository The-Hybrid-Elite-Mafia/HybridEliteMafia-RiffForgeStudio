Two songs saved and bounced with the released RiffForge Studio 0.1.3
(commit 48e1651), with its own SAVE and BOUNCE buttons. The bounces were then
packed to 24-bit FLAC. tests/gates_sound.cpp opens them with today's code and
bounces them again: the sound must be the same.

song1  factory knobs. Three tracks: centre, a bit left, hard right. Strings on
       the piano roll; 808 and banjo pads.
song2  the same tracks. 808 on the piano roll with glide and saturation,
       Harmonic Drive 0.9 (banjo pads that ring), beat panned left, an echo.

Both have Exciter Type on PLUCK and no hats: LOOP starts a string with random
noise, and random numbers and hat edges come out a little different from each
compiler.
