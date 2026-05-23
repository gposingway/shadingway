# Shadingway - A Tutorial

> A friendly walk-through for anyone curious about what Shadingway does, why it
> exists, and whether you should bother installing it.
>
> No prior knowledge of graphics programming required. If you can find your
> Final Fantasy XIV folder, you can follow this.

---

## Come sit beside me

Before we talk about Shadingway, I want to show you something most people
never see - a single frame of Final Fantasy XIV, drawn slowly enough that
we can point at the parts that matter.

One frame takes about a sixtieth of a second. In that span the game does
a remarkable amount of work, in a very specific order. Once you understand
that order, you will understand exactly where REST sits, where Shadingway
sits, and why both exist. After that, the question of when you would
install Shadingway answers itself.

So. Come closer. Let's walk through one frame together.

---

## A single frame, walked through

The game receives its cue. The sixtieth of a second begins.

> **First**, FFXIV draws the **sky**, far away and behind everything else.
>
> **Then**, it draws the **world** - the buildings, the ground, the trees,
> the still things that aren't moving. As it does this, the renderer is
> also computing, quietly and invisibly, _information about each surface_:
> which way it's facing, how far away it is, what it's made of.
>
> **Then**, it draws the **moving things** - your character, the people
> around you, the leaves in the wind, the flicker of a torch. Again, more
> hidden information: the direction each pixel is moving, frame to frame.
>
> **Then**, it draws **lighting, shadow, and atmospheric effects** -
> still in the world, still beneath the menus.
>
> **Then, and only then**, it draws the **interface on top**: the
> hotbar, the chat log, the party list, the floating names. Crisp,
> unblurred, sharp as a printed page.
>
> **Finally**, the frame is sent to your monitor. You see it.

That is the order. Sky → world (with hidden information) → moving things
(with more hidden information) → lighting → UI → screen.

Hold that picture in your head. We'll be pointing at it for the rest of
the tutorial.

---

## What ReShade is, and what it cannot see

You almost certainly have ReShade installed already. It's the small program
that lets you load community-made effects - depth of field, color grading,
sharpening, that beautiful filmic look in everyone's screenshots.

Here is what your tutor wants you to understand before anything else:
**ReShade does not know it is in Final Fantasy XIV.** It sits between
the game and your graphics card, watching draw commands fly past, and at
the end of the frame it applies whichever effects you've enabled. To
ReShade, the character and the hotbar are made of the same thing: pixels
and triangles. It cannot tell them apart.

This is the source of every problem old ReShade users remember:

- Depth of field that blurs your hotbar
- Bloom that haloes your chat log
- Color grading that yellows the menu text

ReShade is doing exactly what you asked it to do. It is applying the
effect to the _whole picture_, because the whole picture is all it sees.

The community has spent years solving this. The first half of the solution
has a name, and you may already know it.

---

## REST: the friend who taught ReShade _when_

REST stands for _ReShade Effect Shader Toggler_. It is a small addon,
written by friends in the FFXIV ReShade community, that does one thing
beautifully well:

> It tells ReShade, "Apply your effects on the world - but stop before
> the UI is drawn."

Remember the order of the frame? Sky, world, moving things, lighting,
UI. REST taps ReShade on the shoulder at exactly the right moment, just
before that final UI step. The world gets the effects. The HUD lands on
top, untouched, crisp.

Almost every Final Fantasy XIV ReShade preset shipped in the last several
years says "requires REST" in its readme. This is why. REST is the reason
your friend's screenshots have soft, dreamy bokeh on the scenery and
needle-sharp text in the chat box.

REST solved the question of **when** to apply effects.

But the question of **what data** is available _while_ those effects run

- that question stayed open. ReShade still doesn't know that one pixel
  is a wall five meters away and another pixel is a moving leaf two meters
  away. It just sees colors.

That's where Shadingway begins.

---

## Shadingway: the friend that teaches ReShade _what_

Walk back to the frame in your head. Go all the way back to the early
steps, when the game was drawing the world and the moving things, and
quietly computing all that hidden information underneath.

Shadingway is watching that part.

While the game is drawing your character and computing, internally:

- The **depth** of every pixel (how far from the camera)
- The **normal** of every pixel (which direction the surface is facing)
- The **motion vector** of every pixel (which direction it's moving)
- The **material** of every pixel (rough metal? smooth skin? wet stone?)
- The **view and projection matrices** (where the camera is, what it can see)

…Shadingway is gently copying that information aside and labeling it.
Then, when ReShade's effects run later in the frame, Shadingway hands
the labels to them by name. A shader author writes:

```
texture mv : MOTIONVECTORS;
texture normals : NORMALS;
uniform float4x4 g_View < source = "g_View"; >;
```

…and it just works. The shader receives the actual data the game computed
internally, no longer guessing from finished colors.

If REST taught ReShade _when_ to paint, Shadingway taught it _what is
being painted_.

---

## What this new sight enables

These five pieces of information - depth, normals, motion, materials,
view matrix - are the building blocks of every serious post-processing
technique. Without them, ReShade is doing watercolor. With them, it can
do, among other things:

| Effect                                                           | Needs                       |
| ---------------------------------------------------------------- | --------------------------- |
| Proper depth of field (focus shifts with what you're looking at) | depth                       |
| Ambient occlusion (soft shadows in corners and crevices)         | depth + normals             |
| Volumetric fog and god rays                                      | depth + view matrix         |
| Real motion blur (the leaf blurs, the still wall doesn't)        | motion vectors              |
| Temporal anti-aliasing (smooths jagged edges across frames)      | motion vectors + depth      |
| Ray-traced approximations of global illumination                 | depth + normals + materials |
| Wetness, frost, and material-aware grading                       | materials                   |

You don't need to know how any of these work. You only need to know that
none of them work well - or at all - without the data Shadingway exposes.

The presets that ask for Shadingway are presets that want to do real
graphics, not just color grading. As more shader authors discover what's
now possible in FFXIV specifically, you will see more of them.

---

## Two ways Shadingway can sit in your folder

Here is one of the design choices I most admire in Shadingway. It does
not compete with REST. It does not say "install me instead." It looks
around to see whether REST is already in the folder, and behaves
accordingly.

### Cooperative Mode - when REST is also installed

This is the common case for FFXIV. REST is already doing its job - telling
ReShade when to render. Shadingway notices this on startup, steps quietly
out of REST's way, and contributes only the engine-data layer. REST keeps
the timing. Shadingway adds the map. Your existing presets that rely on
REST continue to work exactly as before; new presets that ask for motion
vectors or normals now have them.

### Standalone Mode - when REST is not installed

If REST is absent (perhaps you're on a fresh setup, or you're a developer
testing in isolation), Shadingway does both jobs itself: timing AND data.
It uses the same techniques REST uses for timing - and goes further,
recognizing FFXIV's shaders not just by their fingerprint but by their
_shape_, so that when the game patches and the fingerprints change,
Shadingway can still find its way.

You don't choose between these modes. Shadingway picks the right one
when the game launches, based on what it finds beside it.

---

## When you would install Shadingway

Reach for Shadingway when:

> **You're using a preset that asks for it.** The preset's readme will say
> something like "requires Shadingway" or "uses engine semantics
> (MOTIONVECTORS, NORMALS, …)." That's your cue.

> **You want to write a preset that does more than color grading.** If
> you've ever wished your depth of field actually focused on what your
> character is looking at, or that motion blur only blurred the moving
> things, this is the layer that makes those wishes possible.

> **You build tools around ReShade.** Shadingway exposes a local HTTP API
> on `127.0.0.1:48756` - about forty-five endpoints' worth of inspection,
> live signature reloading, and diagnostics. If you're writing a companion
> app, this is your interface.

> **You're a curious tinkerer.** Shadingway's overlay shows you which of
> the game's shader groups it has recognized, how well its classification
> is holding up, which engine textures it's currently publishing, and how
> much performance budget it's using. It is a window into the renderer
> that no other tool gives you.

---

## When you can leave it on the shelf

You don't need Shadingway if:

- Your preset is purely color grading, sharpening, or bloom and you're
  happy with how it looks today.
- You're not running REST and you have no plans to install it.
- You're not interested in writing or modifying presets.

There is no shame in this. The post-processing tradition in this community
has always had room for "I just want it to look nicer," and Shadingway is
not for that audience. It is for the audience asking "what _more_ could
this look like?"

---

## How to install (brief)

1. **Confirm ReShade with Add-on Support is installed.** Plain ReShade
   doesn't load addons. The installer asks you about this; if you said
   no last time, re-run it and say yes.
2. **Drop `Shadingway.addon` into your game folder** - the same folder
   that contains `ffxiv_dx11.exe`, alongside ReShade itself.
3. **Launch the game.** Open ReShade (the default key is Home), and
   look for "Addons" in the menu. Shadingway will be listed there.
4. **If REST is also installed**, Shadingway will quietly enter
   Cooperative Mode. You don't have to do anything. The overlay will
   tell you which mode it's in.
5. **Reload your effects** (the Reload button in ReShade's main pane)
   so any preset that wants Shadingway's data picks it up.

That's it. Most users never need to open the Shadingway pane again. The
addon's job is to sit quietly and make the data available; the user-facing
work happens in the presets that consume it.

---

## A closing word - names and shapes

I want to leave you with one idea, because it explains a great deal about
why Shadingway is built the way it is.

The game patches. When it does, the shaders inside it change. The names
and fingerprints - the "hashes" the community has been collecting for
years - go out of date. Every patch, the REST signature INI has to be
updated by hand by the community before the old presets work again.

Shadingway approaches this differently. It still uses the hash list (it
even reads REST's, gratefully, as a starting point). But underneath, it
also learns the _shape_ of each shader - what kind of inputs it takes,
what kind of outputs it produces, what its rough internal structure
looks like. When a patch arrives and changes the hashes, Shadingway can
still recognize a shader by its shape, the way you can still recognize
a friend who has cut their hair.

The mantra, from the project's own philosophy doc:

> Everything has a signature, everything has a shape.
> Discover the shape and take note.
> When things change, name by shape.

That's the deeper reason this project exists. Not just to expose engine
data once, but to expose it _durably_ - across patches, across renderer
rewrites, across whatever the future holds for Final Fantasy XIV's
rendering pipeline.

You've now walked through a frame, met the two friends who teach ReShade
when and what, and learned the philosophy that keeps this all working
when the ground shifts. That's enough for one sitting.

If you want to go deeper, the [PHILOSOPHY.md](PHILOSOPHY.md) and
[STATE.md](STATE.md) docs are waiting whenever you're ready.

Welcome to the room behind the door.
