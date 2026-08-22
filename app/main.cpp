// A plain main() rather than SDL's entry-point shim, so the editor stays a
// console program that takes file arguments on every platform. SDL then has to
// be told the process is already up, which is what SDL_SetMainReady does below.
// With SDL_MAIN_HANDLED set, SDL_main.h leaves main() alone and only declares
// SDL_SetMainReady.
#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "base/base_arena.h"
#include "base/base_string.h"
#include "config/config.h"
#include "editor/command.h"
#include "editor/editor.h"
#include "editor/file_watch.h"
#include "editor/filetype.h"
#include "editor/lsp.h"
#include "platform/platform_sdl.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"
#include "render/render_editor.h"
#include "render/theme.h"
#include "os/os_file.h"

#include <stdio.h>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace {

constexpr i32 kInitialWidth = 1200;
constexpr i32 kInitialHeight = 800;

// Renders one frame to a file and exits. Useful for checking the renderer
// without a display, and for capturing what the editor actually looks like.
bool SaveScreenshot(SDL_Renderer *renderer, const char *path) {
  SDL_Surface *surface = SDL_RenderReadPixels(renderer, nullptr);
  if (!surface) {
    fprintf(stderr, "SDL_RenderReadPixels failed: %s\n", SDL_GetError());
    return false;
  }
  bool ok = SDL_SaveBMP(surface, path);
  if (!ok) fprintf(stderr, "SDL_SaveBMP failed: %s\n", SDL_GetError());
  SDL_DestroySurface(surface);
  return ok;
}

struct App {
  Arena *arena;
  // The atlas is rebuilt whenever the font size changes, so it gets an arena of
  // its own that can be cleared wholesale rather than growing on every zoom.
  Arena *font_arena;

  SDL_Window *window;
  SDL_Renderer *renderer;

  GlyphAtlas atlas;
  DrawList draw;
  RenderContext render;
  Editor editor;

  String8 font_path;
  String8 font_face;
  u32 wake_event;
  // Periodically wakes the idle event loop so the file-change watcher runs even
  // when the user is not touching the keyboard.
  SDL_TimerID watch_timer;
};

// ---------------------------------------------------------------------------
// Clipboard
//
// Installed into the editor as function pointers, so nothing in core/ has to
// know that SDL exists.
// ---------------------------------------------------------------------------

String8 ClipboardRead(Arena *arena) {
  if (!SDL_HasClipboardText()) return String8{nullptr, 0};

  char *text = SDL_GetClipboardText();
  if (!text) return String8{nullptr, 0};

  String8 result = PushStr8Copy(arena, Str8C(text));
  SDL_free(text);
  return result;
}

void ClipboardWrite(String8 text) {
  TempArena scratch = ScratchBegin();
  SDL_SetClipboardText(PushCStr(scratch.arena, text));
  ScratchEnd(scratch);
}

void EditorWake(void *user_data) {
  App *app = (App *)user_data;
  if (app == nullptr || app->wake_event == 0) return;

  SDL_Event event = {};
  event.type = app->wake_event;
  (void)SDL_PushEvent(&event);
}

// How often the idle loop is nudged to re-stat open files. The scan itself is
// throttled independently, so this only sets the upper bound on how stale a
// "live" reload can be.
constexpr u32 kFileWatchIntervalMs = 1000;

// Runs on SDL's timer thread, so it does no editor work of its own -- it just
// wakes the main loop, which then runs the watcher on the main thread.
Uint32 SDLCALL FileWatchTimer(void *user_data, SDL_TimerID timer_id, Uint32 interval) {
  (void)timer_id;
  EditorWake(user_data);
  return interval;  // reschedule at the same cadence
}

// Feeds a text-input event to the editor, one codepoint at a time. SDL has
// already resolved layout and dead keys by this point.
void HandleTextInput(Editor *ed, const char *text) {
  String8 utf8 = Str8C(text);
  for (u64 i = 0; i < utf8.size;) {
    DecodedCodepoint decoded = Utf8Decode(utf8, i);
    if (decoded.codepoint != 0) {
      EditorProcessChord(ed, KeyChordChar(decoded.codepoint));
    }
    i += Max(decoded.advance, (u32)1);
  }
}

void SyncScreenSize(App *app) {
  i32 width = 0, height = 0;
  SDL_GetWindowSizeInPixels(app->window, &width, &height);
  EditorSetScreen(&app->editor, RenderScreenCells(&app->render, width, height));
}

// Rebuilds the glyph atlas at the editor's current font size. Because layout is
// in cells, resizing the grid afterwards is the same path a window resize
// takes.
bool RebuildFont(App *app) {
  GlyphAtlasDestroy(&app->atlas);
  ArenaClear(app->font_arena);

  if (!GlyphAtlasInit(&app->atlas, app->font_arena, app->renderer, app->font_path,
                      app->editor.font_size, app->font_face)) {
    return false;
  }

  RenderContextInit(&app->render, &app->draw, &app->atlas);
  app->render.theme = ThemeFromConfig(&app->editor.config);
  SyncScreenSize(app);
  return true;
}

[[nodiscard]] bool HasMouseCapture(const Editor *ed) {
  return ed && ed->mouse.capture.kind != MouseCaptureKind::None;
}

[[nodiscard]] KeyMod CurrentModifierSnapshot() {
  return KeyModFromSDLMod(SDL_GetModState());
}

[[nodiscard]] SDLMouseTranslateContext MouseTranslateContextFromApp(const App *app, KeyMod modifiers) {
  SDLMouseTranslateContext context = {};
  if (!app) return context;
  context.window = app->window;
  context.renderer = app->renderer;
  context.cell_width = app->render.cell_width;
  context.cell_height = app->render.cell_height;
  context.modifiers = modifiers;
  context.captured_button =
      HasMouseCapture(&app->editor) ? app->editor.mouse.capture.button : MouseButton::None;
  return context;
}

void SyncMouseCapture(bool enabled) {
  if (SDL_CaptureMouse(enabled)) return;
  fprintf(stderr, "SDL_CaptureMouse(%s) failed: %s\n", enabled ? "true" : "false", SDL_GetError());
}

[[nodiscard]] bool ResolveConfigLsp(Arena *arena, LspLanguage language, String8 language_id,
                                    String8 root, LspServerCommand *command, void *user_data) {
  Editor *ed = (Editor *)user_data;
  return ConfigResolveLspCommand(arena, &ed->config, language, language_id, root, command);
}

void ApplyConfigPresentation(App *app) {
  if (!app) return;
  const Config *config = &app->editor.config;

  app->render.theme = ThemeFromConfig(config);

  String8 font_path = app->font_path;
  String8 font_face = app->font_face;
  f32 font_size = app->editor.font_size;

  if (config->has_font_path) font_path = config->font_path;
  if (config->has_font_face) font_face = config->font_face;
  if (config->has_font_size) font_size = config->font_size;

  // Env vars still win over the config file, matching startup precedence.
  if (const char *env_font = SDL_getenv("EDITOR_FONT")) {
    font_path = Str8C(env_font);
    font_face = String8{nullptr, 0};
  }
  if (const char *env_face = SDL_getenv("EDITOR_FONT_FACE")) {
    font_face = Str8C(env_face);
  }
  if (const char *env_size = SDL_getenv("EDITOR_FONT_SIZE")) {
    f32 parsed = (f32)SDL_atof(env_size);
    if (parsed > 4.0f) font_size = parsed;
  }

  bool font_changed = !Str8Match(font_path, app->font_path) || !Str8Match(font_face, app->font_face) ||
                      font_size != app->editor.font_size;
  app->font_path = PushStr8Copy(app->arena, font_path);
  app->font_face = PushStr8Copy(app->arena, font_face);
  if (font_size != app->editor.font_size) EditorSetFontSize(&app->editor, font_size);
  if (font_changed) app->editor.font_size_changed = true;
}

void OnConfigApplied(void *user_data) { ApplyConfigPresentation((App *)user_data); }

void ProcessMouseEvent(App *app, const MouseEvent &event) {
  if (!app || event.action == MouseAction::None) return;

  bool had_capture = HasMouseCapture(&app->editor);
  EditorProcessMouse(&app->editor, event);
  bool has_capture = HasMouseCapture(&app->editor);

  if (!had_capture && has_capture) SyncMouseCapture(true);
  else if (had_capture && !has_capture) SyncMouseCapture(false);
}

}  // namespace

int main(int argc, char **argv) {
  SDL_SetMainReady();

  // Detach the console when we are its only process (Explorer double-click).
  // Keep it when launched from an existing terminal so stderr/stdout still work.
#if defined(_WIN32)
  DWORD process_ids[2];
  DWORD count = GetConsoleProcessList(process_ids, 2);
  if (count == 1) {
    FreeConsole();
  }
#endif

  Arena *arena = ArenaAlloc(GB(1));

  // --screenshot <path>: draw one frame, save it, exit. Everything else on the
  // command line is a file to open.
  const char *screenshot_path = nullptr;
  const char *startup_keys = nullptr;
  const char *dump_path = nullptr;
  int file_argc = 0;
  char *file_argv[64];
  for (int i = 1; i < argc; i += 1) {
    if (SDL_strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
      screenshot_path = argv[i + 1];
      i += 1;
      continue;
    }
    // --keys replays a binding spec at startup, which is how the renderer gets
    // exercised in a particular state without a human at the keyboard.
    if (SDL_strcmp(argv[i], "--keys") == 0 && i + 1 < argc) {
      startup_keys = argv[i + 1];
      i += 1;
      continue;
    }
    // --dump writes the final cursor position and mode, in the same shape vim's
    // line(".") / col(".") report them. Comparing against real vim needs this:
    // most motions move the cursor without touching the text.
    if (SDL_strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
      dump_path = argv[i + 1];
      i += 1;
      continue;
    }
    if (file_argc < (int)ArrayCount(file_argv)) file_argv[file_argc++] = argv[i];
  }

  // ---- font ----
  // Discovery first; [font] from config and EDITOR_FONT* env vars layer on in
  // ApplyConfigPresentation after the editor loads config.
  String8 font_face = String8{nullptr, 0};
  String8 font_path = GlyphAtlasFindMonospaceFont(arena, &font_face);
  f32 font_size = kFontSizeDefault;

  if (const char *env_font = SDL_getenv("EDITOR_FONT")) {
    font_path = Str8C(env_font);
    font_face = String8{nullptr, 0};
  }
  // Which face to take out of a .ttc collection.
  if (const char *env_face = SDL_getenv("EDITOR_FONT_FACE")) {
    font_face = Str8C(env_face);
  }
  if (const char *env_size = SDL_getenv("EDITOR_FONT_SIZE")) {
    f32 parsed = (f32)SDL_atof(env_size);
    if (parsed > 4.0f) font_size = parsed;
  }
  if (font_path.size == 0) {
    fprintf(stderr,
            "No monospace font found. Set EDITOR_FONT to a .ttf path.\n");
    return 1;
  }

  // ---- SDL ----
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }

  App *app = PushStruct(arena, App);
  app->arena = arena;
  app->font_arena = ArenaAlloc(MB(64));
  app->font_path = PushStr8Copy(arena, font_path);
  app->font_face = PushStr8Copy(arena, font_face);

  app->window = SDL_CreateWindow("1coder", kInitialWidth, kInitialHeight,
                                 SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
  if (!app->window) {
    fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
    return 1;
  }

  app->renderer = SDL_CreateRenderer(app->window, nullptr);
  if (!app->renderer) {
    fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
    return 1;
  }
  SDL_SetRenderVSync(app->renderer, 1);

  if (!GlyphAtlasInit(&app->atlas, app->font_arena, app->renderer, app->font_path, font_size,
                      app->font_face)) {
    fprintf(stderr, "Could not load font: %.*s\n", (int)font_path.size, (char *)font_path.str);
    return 1;
  }

  DrawInit(&app->draw, arena, app->renderer, &app->atlas);
  RenderContextInit(&app->render, &app->draw, &app->atlas);
  app->wake_event = SDL_RegisterEvents(1);

  // ---- editor ----
  i32 width = 0, height = 0;
  SDL_GetWindowSizeInPixels(app->window, &width, &height);
  EditorInit(&app->editor, arena, RenderScreenCells(&app->render, width, height));
  app->editor.on_config_applied = OnConfigApplied;
  app->editor.on_config_applied_user_data = app;
  app->editor.font_size = font_size;
  app->editor.clipboard.read = ClipboardRead;
  app->editor.clipboard.write = ClipboardWrite;
  app->editor.wake = EditorWake;
  app->editor.wake_user_data = app;
  app->watch_timer = SDL_AddTimer(kFileWatchIntervalMs, FileWatchTimer, app);

  EditorConfigLoad(&app->editor, String8{}, false);
  ApplyConfigPresentation(app);
  if (app->editor.font_size_changed) {
    app->editor.font_size_changed = false;
    if (!RebuildFont(app)) return 1;
    app->render.theme = ThemeFromConfig(&app->editor.config);
  } else {
    app->render.theme = ThemeFromConfig(&app->editor.config);
  }

  EditorLspConfig lsp = {};
  lsp.wake = EditorWake;
  lsp.wake_user_data = app;
  lsp.resolve_command = ResolveConfigLsp;
  lsp.resolve_command_user_data = &app->editor;
  EditorLspEnable(&app->editor, &lsp);

  // Files named on the command line, each in its own split after the first.
  for (int i = 0; i < file_argc; i += 1) {
    BufferHandle handle = FiletypeOpen(&app->editor, Str8C(file_argv[i]));
    if (handle.index == 0) continue;
    if (i > 0) (void)EditorSplit(&app->editor, Axis2::X);
    EditorShowBuffer(&app->editor, handle);
  }

  if (startup_keys) EditorProcessSpec(&app->editor, Str8C(startup_keys));

  if (dump_path) {
    View *view = EditorFocusedView(&app->editor);
    Buffer *buffer = EditorFocusedBuffer(&app->editor);
    if (view && buffer) {
      u64 line = ViewCursorLine(view, buffer);
      // Byte column, 1-based, which is what vim's col(".") returns.
      u64 column = view->cursor - BufferOffsetFromLine(buffer, line) + 1;
      String8 mode = VimModeName(view->vim.mode);

      TempArena scratch = ScratchBegin();
      String8 text = PushStr8F(scratch.arena, "%llu:%llu %.*s\n",
                               (unsigned long long)(line + 1), (unsigned long long)column,
                               (int)mode.size, (char *)mode.str);
      (void)OsFileWrite(Str8C(dump_path), text);
      ScratchEnd(scratch);
    }
  }

  // A startup key sequence may have zoomed, so settle the font before drawing.
  if (app->editor.font_size_changed) {
    app->editor.font_size_changed = false;
    if (!RebuildFont(app)) return 1;
  }

  if (dump_path && !screenshot_path) {
    EditorDestroy(&app->editor);
    GlyphAtlasDestroy(&app->atlas);
    SDL_DestroyRenderer(app->renderer);
    SDL_DestroyWindow(app->window);
    SDL_Quit();
    return 0;
  }

  if (screenshot_path) {
    SDL_GetWindowSizeInPixels(app->window, &width, &height);
    SDL_SetRenderDrawColor(app->renderer, 0, 0, 0, 255);
    SDL_RenderClear(app->renderer);
    RenderEditor(&app->render, &app->editor, width, height);

    bool ok = SaveScreenshot(app->renderer, screenshot_path);
    SDL_RenderPresent(app->renderer);

    EditorDestroy(&app->editor);
    GlyphAtlasDestroy(&app->atlas);
    SDL_DestroyRenderer(app->renderer);
    SDL_DestroyWindow(app->window);
    SDL_Quit();
    return ok ? 0 : 1;
  }

  SDL_StartTextInput(app->window);
  KeyMod mouse_modifiers = CurrentModifierSnapshot();

  // ---- main loop ----
  while (!app->editor.quit) {
    SDL_Event event;
    // Block until something happens: an editor is idle almost all the time, and
    // spinning a render loop at the refresh rate to redraw identical pixels
    // would burn a core for nothing.
    if (!SDL_WaitEvent(&event)) break;

    do {
      switch (event.type) {
        case SDL_EVENT_QUIT:
          app->editor.quit = true;
          break;

        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
          SyncScreenSize(app);
          break;

        case SDL_EVENT_WINDOW_MOUSE_ENTER:
        case SDL_EVENT_WINDOW_MOUSE_LEAVE:
          break;

        case SDL_EVENT_WINDOW_FOCUS_GAINED:
          mouse_modifiers = CurrentModifierSnapshot();
          // Returning to the editor is the moment external edits are most
          // likely to have piled up, so reconcile them at once rather than
          // waiting for the next timer tick.
          EditorFileWatchScan(&app->editor);
          break;

        case SDL_EVENT_WINDOW_FOCUS_LOST:
          ProcessMouseEvent(app, MouseEventFromSDLEvent(&event, MouseTranslateContextFromApp(app, mouse_modifiers)));
          mouse_modifiers = KeyMod::None;
          break;

        case SDL_EVENT_KEY_DOWN: {
          mouse_modifiers = KeyModFromSDLMod(event.key.mod);
          KeyChord chord = KeyChordFromSDLKeyEvent(&event.key);
          if (KeyChordValid(chord)) EditorProcessChord(&app->editor, chord);
          break;
        }

        case SDL_EVENT_KEY_UP:
          mouse_modifiers = KeyModFromSDLMod(event.key.mod);
          break;

        case SDL_EVENT_TEXT_INPUT:
          HandleTextInput(&app->editor, event.text.text);
          break;

        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_WHEEL:
          ProcessMouseEvent(app, MouseEventFromSDLEvent(&event, MouseTranslateContextFromApp(app, mouse_modifiers)));
          break;

        default:
          break;
      }
      // Drain anything else already queued before drawing, so a burst of
      // keystrokes produces one frame rather than one frame each.
    } while (!app->editor.quit && SDL_PollEvent(&event));

    if (app->editor.quit) break;

    (void)EditorTick(&app->editor);

    // Zoom asks for a new font size; rebuilding the atlas is the app's job.
    if (app->editor.font_size_changed) {
      app->editor.font_size_changed = false;
      if (!RebuildFont(app)) {
        fprintf(stderr, "Could not rebuild the font at size %.1f\n",
                (double)app->editor.font_size);
        break;
      }
    }

    SDL_GetWindowSizeInPixels(app->window, &width, &height);
    SDL_SetRenderDrawColor(app->renderer, 0, 0, 0, 255);
    SDL_RenderClear(app->renderer);

    RenderEditor(&app->render, &app->editor, width, height);

    SDL_RenderPresent(app->renderer);
  }

  SDL_StopTextInput(app->window);
  if (app->watch_timer) SDL_RemoveTimer(app->watch_timer);
  if (HasMouseCapture(&app->editor)) SyncMouseCapture(false);
  EditorDestroy(&app->editor);
  GlyphAtlasDestroy(&app->atlas);
  SDL_DestroyRenderer(app->renderer);
  SDL_DestroyWindow(app->window);
  SDL_Quit();

  return 0;
}
