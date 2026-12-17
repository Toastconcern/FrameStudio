# Sharing environments on GitHub

Frame Home's **Get from GitHub** page lists the environments in GitHub repos. The default repo is
**github.com/Toastconcern/FrameEnvironments**. It is always listed and can't be removed. Anyone can add more repos
with **Add a GitHub link**, which accepts any link into a repo, such as `github.com/name/repo` or
`https://github.com/name/repo/releases`. Added repos are saved in `~/frame-home/sources.txt`, one `owner/repo` per
line.

The repo must be **public**. Frame Home reads it without signing in.

## What it reads

Frame Home looks for `.fenv` (one environment) and `.fbundle` (several environments in one file) files. A repo can
share them in either of two ways, or both:

1. **Attached to a release.** Make a release and attach the files to it. Every release is read. If the same file name
   is in more than one release, only the newest release's copy is listed. The page shows the release's name and the
   download count.
2. **Committed to the repo.** Put the files in any folder on the default branch. The folder name is shown under the
   environment, so folders work as categories:

   ```
   FrameEnvironments/
     README.md
     Nature/
       Winter Lodge.fenv
       Desert Terrace.fenv
     Space/
       Quest Dome.fenv
     Packs/
       Starter Pack.fbundle
   ```

   GitHub refuses files over 100 MB in a normal commit. Bigger environments go either in **Git LFS**
   (`git lfs track "*.fenv" "*.fbundle"`), which Frame Home follows to the real file, or in a release, which allows up
   to 2 GB per file.

Every other file in the repo is ignored.

## Describing an environment (environment.json)

The repo can say how each environment is shown. Give it a folder with an `environment.json`, a picture and the
file:

```
Winter Lodge/
  environment.json
  preview.jpg
  Winter Lodge.fenv
```

```json
{
  "name": "Winter Lodge",
  "version": "1.2",
  "author": "Toastconcern",
  "description": "Snowed-in lodge with a fireplace. 1.2: warmer light and the porch opened up.",
  "image": "preview.jpg",
  "date": "2026-12-10",
  "file": "Winter Lodge.fenv"
}
```

Every field is optional:

| Field | What it does | If it's left out |
|---|---|---|
| `name` | The title shown | The name saved in the file |
| `version` | Shown as v1.2. A higher version under the same file name is offered as an **Update** to people who have the old one | The version saved in the file, if any |
| `author` | Shown as "by …" | Nothing |
| `description` | Up to two lines under the title, all of it on the environment's own page | Nothing |
| `image` | The picture: PNG or JPG in the folder, up to 4096×4096 (a 16:9 picture fits best) | `preview.jpg`, `preview.png`, `image.jpg`, `image.png` or `thumb.png` in the folder, else the picture saved in the file |
| `date` | When it was added or last updated (`YYYY-MM-DD`). Used to sort by **Newest** and to show a **New** badge for 7 days | Not sorted as new. Files attached to a release use the release's date instead |
| `file` | The `.fenv` / `.fbundle` in the folder | The folder's only `.fenv` / `.fbundle` |

The folder name is shown under the environment, like a category. The page can be searched and sorted by
**Newest**, **Most popular** (downloads, plus the repo's GitHub stars) or **A to Z**. Stars are the repo's, so star
the repo to show you like its environments. Paths stay inside the folder: `..` and absolute
paths are ignored.

To publish an update, replace the `.fenv` (same file name), raise `version`, and update the description if you
like.

## What makes a file listed

Before a file is listed, Frame Home fetches the end of the file, where a zip keeps its table of contents, and checks:

- a `.fenv` contains `fenv.json`;
- a `.fbundle` contains `bundle.json`.

Anything else is left out, so a renamed game or app with the right extension is never shown. If the `.fenv` has a
`thumb.png`, that becomes its picture in the list. Frame Studio adds one when it packs an environment.

When someone presses **Get**, the whole file is downloaded and checked again: it must open as a Frame environment or
bundle before it's added to the headset.

Make the files with Frame Studio (or `fenv-tool pack` / `fenv-tool convert`). Those already have everything above.

## Limits

- GitHub allows 60 unauthenticated API requests per hour per network. Each repo costs two (releases and file list), so
  pressing Refresh many times in a row with many repos added can hit that limit for a while.
- Up to 400 environments are listed in total.
- Each `environment.json` and picture is one more download when the list is fetched. Keep pictures small (a 1280×720 JPG is plenty).
