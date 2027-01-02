Completely overhauls how CLI args are parsed. Prior discussion [here](https://discord.com/channels/203559236729438208/784594576223633478/1580068851469525054). Validation is much stricter (e.g. you can't pass `--samplerate` to `lmms dump`). The new CLI is as follows:

- `lmms`: Start lmms in normal GUI mode
- `lmms bundle`: Create a project bundle
- `lmms compress`: Compress `.mmp` -> `.mmpz`
- `lmms dump`: Uncompress `.mmpz` -> `.mmp`
- `lmms help`: Show help
- `lmms render`: Render project file to an audio file
- `lmms upgrade`: Render each track in a project file to audio file

Notable changes:

- `lmms rendertracks` is now `lmms render --tracks` or `lmms render -t`
- The default output directory name when none is provided to `lmms render --tracks` is now the project file name + ".tracks", so `lmms render --tracks song.mmp` makes `song.tracks/`
- `lmms makebundle` is now `lmms bundle`, as "bundle" is already a verb as well as a noun
- The default bundle name when none is provided to `lmms bundle` is now the project file name without an extension + ".bundle", so `lmms bundle song.mmp` makes `song.bundle/`
- `lmms --import` is no more, importing is automatic based off input file extension
- The broken `-geometry` flag has been swapped for `--qwindowgeometry` (not sure how long that has been broken for)
- Input file paths are no longer positional and can appear anywhere in the args list, as long as they don't begin with `-` (and if they do, you should be putting that filename in quotes lol)
- Args in the format `--foo=bar` are also accepted and equivalent to `--foo bar`
- Fixed a regression I introduced in #8729 where `lmms render` and `lmms rendertracks` both fail if the output file path doesn't already exist (how embarrassing)

# TODO

- [ ] Revert unnecessary formatting changes
- [ ] Make `lmms help` just open the actual manpage on non-Windows non-Haiku systems
  - [ ] Make `lmms help` just open the manpage but rendered to HTML on Windows or Haiku systems. This would require mandoc as a build dependency, which isn't available for either, so this is probably a non-starter.
- [ ] Rebase this on my manpage PR because I'm a dummy and didn't just branch off of that lol
- [ ] Super triple-check everything because I keep introducing regressions like a moron

