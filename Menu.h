// Menu.h
// View-stack-based menu system for the OLED + encoder UI.
//
// Replaces the v0.2 design (MainMenu owning a flat list of Submenu*
// with a 3-boolean state machine) with:
//
//   View       — anything that draws to the OLED and consumes encoder
//                events. Long-press cancels by popping itself off the
//                view stack without committing.
//   ViewStack  — the navigation history. Push to enter, pop to leave.
//                Hierarchical navigation comes for free once we go
//                polyphonic (a top-level "Voice 1 → Voice 2 → …" view
//                sits above the per-voice list).
//   MenuItem   — a row in a MenuListView. Pressing the row either
//                pushes an editor view (numeric, single-select), or
//                fires inline (toggle). Different from a View because
//                an item only ever exists *inside* a list — it doesn't
//                draw a full screen on its own.
//
// This is the Phase-A architecture. Behaviour parity with v0.2 is the
// goal of the first commit; feature work (long-press cancel, toggle
// flash, scale-name truncation, etc.) lands on this skeleton in Phase B.

#pragma once
#include <cstdint>
#include "FakeOled.h"

namespace seq {

class ViewStack;
class View;
class MenuItem;
class MenuListView;

// ============================================================
//  View
// ============================================================
class View {
 public:
  virtual ~View() = default;
  virtual void Draw(FakeOled& oled) const = 0;
  // Encoder events. Defaults are no-ops so subclasses only override what
  // they care about.
  virtual void OnRotate(int /*delta*/) {}
  // The rotate delta the Up button sends. Lists and grids count down the
  // screen, so Up steps back (-1) and moves the cursor up; value editors
  // override it to +1 so Up makes the number bigger.
  virtual int UpDelta() const { return -1; }
  virtual void OnPress()               {}
  virtual void OnLongPress();   // default: pop self if poppable
  void set_stack(ViewStack* s) { stack_ = s; }
  ViewStack* stack() const     { return stack_; }
 protected:
  ViewStack* stack_ = nullptr;
};

// ============================================================
//  ViewStack
// ============================================================
class ViewStack {
 public:
  static constexpr int      kMaxDepth     = 8;
  static constexpr uint32_t kTransitionMs = 150;

  void Push(View* v);
  void Pop();
  View* top() const { return depth_ > 0 ? stack_[depth_ - 1] : nullptr; }
  int   depth() const { return depth_; }
  bool  can_pop() const { return depth_ > 1; }

  // Non-const: drives the push/pop slide animation by reading NowMs().
  // Composites outgoing + incoming view buffers into `oled` during the
  // kTransitionMs window, then settles into a plain top()->Draw.
  void Draw(FakeOled& oled);
  void OnRotate(int delta)        { if (View* v = top()) v->OnRotate(delta); }
  // The Up / Down buttons: a rotate in the direction the top view reads as up.
  void OnUpDown(int up)           { if (View* v = top()) v->OnRotate(up > 0 ? v->UpDelta() : -v->UpDelta()); }
  void OnPress()                  { if (View* v = top()) v->OnPress(); }
  void OnLongPress()              { if (View* v = top()) v->OnLongPress(); }

 private:
  enum class Transition : uint8_t { None, Pushing, Popping };

  View*     stack_[kMaxDepth]      = {nullptr};
  int       depth_                  = 0;
  Transition transition_            = Transition::None;
  View*     outgoing_view_         = nullptr;
  uint32_t  transition_started_ms_ = 0;
};

// ============================================================
//  MenuItem — a row in a MenuListView
// ============================================================
// Tag returned by MenuItem::kind() — used by MenuListView to draw a
// little type-hint icon at the start of each row so users can scan
// "what does pressing this row do?" at a glance.
enum class MenuItemKind : uint8_t {
  Back,           // pops the view stack
  Submenu,        // pushes a child MenuListView
  Toggle,         // inline boolean flip
  Numerical,      // pushes a numerical editor
  SingleSelect,   // pushes a scroll-list editor
  GridSelect,     // pushes a grid editor
  Action,         // fires a callback inline
  Header,         // non-selectable section divider (skipped by the cursor)
};

// Optional title-bar right-side label. If set by the host, every
// MenuListView / edit-view title bar shows this string right-aligned
// (the App layer uses it to keep the active voice visible on every
// menu screen). Return nullptr / empty to omit.
extern const char* (*g_title_right_label_fn)();

class MenuItem {
 public:
  virtual ~MenuItem() = default;
  virtual const char* name() const = 0;
  virtual MenuItemKind kind() const = 0;
  // Writes a line like "CVProb:30" or "Scale:major" into out.
  virtual void Repr(char* out, int cap) const = 0;
  // Pressed while highlighted. Returns a View* to push (the editor),
  // or nullptr to stay in the list. Toggle items mutate inline.
  // `list` is the parent MenuListView (so editors can notify on commit).
  virtual View* OnPressInList(ViewStack& stack, MenuListView& list) = 0;
};

// ============================================================
//  MenuListView — the root navigation list (and any nested list)
// ============================================================
class MenuListView : public View {
 public:
  void SetTitle(const char* t) { title_ = t; }
  void SetItems(MenuItem* const* items, int count);

  typedef void (*CommitCallback)(void* user);
  void SetCommitCallback(CommitCallback cb, void* user) {
    commit_cb_ = cb;
    commit_user_ = user;
  }
  void NotifyCommit() { if (commit_cb_) commit_cb_(commit_user_); }

  void Draw(FakeOled& oled) const override;
  void OnRotate(int delta) override;
  void OnPress() override;

  int highlighted_index() const { return highlighted_; }
  int item_count()         const { return count_; }
  MenuItem* item(int i)    const { return items_ ? items_[i] : nullptr; }

  // Direct jump to a specific item index. Used by the sim's number-key
  // shortcut (1..9). Adjusts scroll window so the target is visible.
  void JumpTo(int index);

  // Audit 3c: brief inverse-flash on a row after an inline-action press
  // (toggle or action item). MenuListView::OnPress sets these automatically
  // when an item's OnPressInList returns nullptr.
  static constexpr int kFlashFrames = 8;   // ~135 ms at 60Hz

 private:
  const char*       title_           = "Menu";
  MenuItem* const*  items_           = nullptr;
  int               count_           = 0;
  int               highlighted_     = 0;
  int               menu_start_idx_  = 0;
  int               total_lines_     = 4;
  CommitCallback    commit_cb_       = nullptr;
  void*             commit_user_     = nullptr;
  // Flash state — set by OnPress, decremented in Draw.
  int               flash_index_                = -1;
  mutable int       flash_frames_remaining_     = 0;
};

// ============================================================
//  Concrete MenuItems
// ============================================================
class ToggleItem : public MenuItem {
 public:
  ToggleItem(const char* name, bool initial) : name_(name), value_(initial) {}
  const char* name() const override { return name_; }
  MenuItemKind kind() const override { return MenuItemKind::Toggle; }
  void Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;
  bool value() const { return value_; }
  void set_value(bool v) { value_ = v; }
 private:
  const char* name_;
  bool        value_;
};

class NumericalItem : public MenuItem {
 public:
  NumericalItem(const char* name, int initial,
                int min_v, int max_v, int step)
      : name_(name), value_(initial),
        min_(min_v), max_(max_v), step_(step) {}
  const char* name() const override { return name_; }
  MenuItemKind kind() const override { return MenuItemKind::Numerical; }
  void Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;

  int  value() const { return value_; }
  void set_value(int v) { value_ = v; }
  int  min_val() const { return min_; }
  int  max_val() const { return max_; }
  int  step()    const { return step_; }

  // Optional display format: render `value / divisor` with `decimals`
  // digits after the point, followed by `suffix`. e.g.
  //   set_display(100, 2, "x") → 400 reads as "4.00x"
  //   set_display(0,   0, "%") → 50 reads as "50%" (raw int + suffix)
  // Default (divisor=0) → raw integer, no suffix. Used by `Repr` and by
  // `NumericalEditView::Draw`'s big-value display.
  void set_display(int divisor, int decimals, const char* suffix) {
    display_divisor_  = divisor;
    display_decimals_ = decimals;
    display_suffix_   = suffix;
  }
  // Render value v under this item's display format into `out`. Used by
  // both Repr (row text) and the edit view (big centred value).
  void format_value(char* out, int cap, int v) const;

 private:
  const char* name_;
  int value_, min_, max_, step_;
  int         display_divisor_  = 0;
  int         display_decimals_ = 0;
  const char* display_suffix_   = nullptr;
};

// Pushes a child MenuListView on press. Used to build hierarchical menus
// (e.g. main menu → "Clock >" → clock submenu list). Long-press in the
// child pops back to the parent via the default View::OnLongPress.
class SubmenuItem : public MenuItem {
 public:
  SubmenuItem(const char* name, MenuListView* child)
      : name_(name), child_(child) {}
  const char* name() const override { return name_; }
  MenuItemKind kind() const override { return MenuItemKind::Submenu; }
  void  Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;
  MenuListView* child() const { return child_; }
 private:
  const char*   name_;
  MenuListView* child_;
};

// A "go back" row at the top of a submenu — pops the view stack on
// press. Stateless: a single shared instance works for every submenu.
// Long-press still pops too; BackItem makes the affordance discoverable.
class BackItem : public MenuItem {
 public:
  const char* name() const override { return "Back"; }
  MenuItemKind kind() const override { return MenuItemKind::Back; }
  void  Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;
};

// One-shot action — fires a callback immediately on press, no editor pushed.
// Used for "Clear CV" / "Clear Trig" etc. (audit 2a) where the user wants
// a single irreversible side-effect, not an ongoing mode toggle.
class ActionItem : public MenuItem {
 public:
  typedef void (*Action)(void* user);
  // If `confirm` is true, pressing the item pushes a ConfirmView with
  // a Yes/No prompt instead of firing immediately. `confirm_prompt`
  // overrides the default prompt text (which is the item's name).
  ActionItem(const char* name, Action action, void* user,
             bool confirm = false, const char* confirm_prompt = nullptr)
      : name_(name), action_(action), user_(user),
        confirm_(confirm), confirm_prompt_(confirm_prompt) {}
  const char* name() const override { return name_; }
  MenuItemKind kind() const override { return MenuItemKind::Action; }
  void  Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;
 private:
  const char* name_;
  Action      action_;
  void*       user_;
  bool        confirm_;
  const char* confirm_prompt_;
};

// "Are you sure?" prompt with No/Yes buttons. Pushed by an ActionItem
// constructed with confirm=true. No is the default highlight (safer);
// long-press = cancel = No. Pressing Yes fires the action and pops.
class ConfirmView : public View {
 public:
  ConfirmView(const char* prompt, void (*on_yes)(void*), void* user,
              MenuListView* parent)
      : prompt_(prompt), on_yes_(on_yes), user_(user), parent_(parent) {}
  void Draw(FakeOled& oled) const override;
  void OnRotate(int delta) override;
  void OnPress() override;
 private:
  const char* prompt_;
  void (*on_yes_)(void*);
  void* user_;
  MenuListView* parent_;
  int   highlighted_ = 0;   // 0 = No (default), 1 = Yes
};

class SingleSelectItem : public MenuItem {
 public:
  SingleSelectItem(const char* name,
                   const char* const* options, int option_count,
                   int initial_index)
      : name_(name), options_(options), option_count_(option_count),
        selected_(initial_index) {}
  const char* name() const override { return name_; }
  MenuItemKind kind() const override { return MenuItemKind::SingleSelect; }
  void Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;

  int  selected_index() const { return selected_; }
  void set_selected_index(int i) { selected_ = i; }
  const char* selected_label() const { return options_[selected_]; }
  const char* const* options() const { return options_; }
  int  option_count() const { return option_count_; }

  // Optional: callback that returns the section name for any option
  // index. Used by SingleSelectEditView to draw section dividers and
  // show the current section in its title bar. Section detection uses
  // pointer-equality on the returned strings — return the same string
  // pointer for every index in a section.
  typedef const char* (*SectionForIndexFn)(int idx);
  void SetSectionForIndex(SectionForIndexFn fn) { section_fn_ = fn; }
  SectionForIndexFn section_for_index_fn() const { return section_fn_; }

  // Optional per-option preview drawer. If set, SingleSelectEditView
  // shrinks its list to 3 rows and calls this in the bottom strip so
  // the user sees something specific to the highlighted option (e.g.
  // a scale's interval pattern as a 12-note piano-roll bar).
  typedef void (*PreviewFn)(int idx, FakeOled& oled,
                            int x, int y, int w, int h);
  void SetPreviewFn(PreviewFn fn) { preview_fn_ = fn; }
  PreviewFn preview_fn() const { return preview_fn_; }

 private:
  const char*        name_;
  const char* const* options_;
  int                option_count_;
  int                selected_;
  SectionForIndexFn  section_fn_ = nullptr;
  PreviewFn          preview_fn_ = nullptr;
};

// Like SingleSelectItem, but the editor lays out options in a grid
// rather than a vertical scroll list. Right choice when you have ≤16
// options with short labels (≤ ~5 chars) — uses screen real estate
// way better than 4-tall scrolling.
//
// Caller picks the column count; the row count derives from
// option_count / cols. Labels are centred in each cell.
class GridSelectItem : public MenuItem {
 public:
  GridSelectItem(const char* name,
                 const char* const* options, int option_count,
                 int initial_index, int cols)
      : name_(name), options_(options), option_count_(option_count),
        selected_(initial_index), cols_(cols) {}
  const char* name() const override { return name_; }
  MenuItemKind kind() const override { return MenuItemKind::GridSelect; }
  void Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;

  int  selected_index() const { return selected_; }
  void set_selected_index(int i) { selected_ = i; }
  const char* selected_label() const { return options_[selected_]; }
  const char* const* options() const { return options_; }
  int  option_count() const { return option_count_; }
  int  cols()         const { return cols_; }

 private:
  const char*        name_;
  const char* const* options_;
  int                option_count_;
  int                selected_;
  int                cols_;
};

// A kMaxSteps-wide binary mutation-lock map. Pressing the row opens a
// grid editor (StepLockEditView) where each cell toggles whether that
// step is frozen against random CV/trig mutation. Stored as a 32-bit
// mask, bit i = step i locked.
class StepLockItem : public MenuItem {
 public:
  explicit StepLockItem(const char* name) : name_(name) {}
  const char* name() const override { return name_; }
  // Reuses the GridSelect type-hint icon — it's a grid editor.
  MenuItemKind kind() const override { return MenuItemKind::GridSelect; }
  void  Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack& stack, MenuListView& list) override;
  uint32_t mask() const { return mask_; }
  void     set_mask(uint32_t m) { mask_ = m; }
 private:
  const char* name_;
  uint32_t    mask_ = 0;
};

// A non-selectable divider row labelling a section of the list (e.g.
// "GLOBAL" / "VOICE 2"). MenuListView skips it when moving the cursor
// and renders it as a dashed line + label. The label is mutable so the
// active-voice section can re-title itself as the voice changes.
class SectionHeaderItem : public MenuItem {
 public:
  explicit SectionHeaderItem(const char* label) { SetLabel(label); }
  const char*  name() const override { return label_; }
  MenuItemKind kind() const override { return MenuItemKind::Header; }
  void  Repr(char* out, int cap) const override;
  View* OnPressInList(ViewStack&, MenuListView&) override { return nullptr; }
  void  SetLabel(const char* label) {
    int n = 0;
    if (label) for (; label[n] && n < 15; ++n) label_[n] = label[n];
    label_[n] = 0;
  }
 private:
  char label_[16] = {0};
};

// ============================================================
//  Editor views — pushed by NumericalItem / SingleSelectItem
// ============================================================
class NumericalEditView : public View {
 public:
  NumericalEditView(NumericalItem* item, MenuListView* parent)
      : item_(item), parent_(parent), draft_(item->value()) {}
  void Draw(FakeOled& oled) const override;
  void OnRotate(int delta) override;
  int  UpDelta() const override { return +1; }   // Up raises the value
  void OnPress() override;       // commit draft, pop
  // OnLongPress inherits default (pop without committing) — audit 3b.
 private:
  NumericalItem* item_;
  MenuListView*  parent_;
  int            draft_;
};

class SingleSelectEditView : public View {
 public:
  SingleSelectEditView(SingleSelectItem* item, MenuListView* parent)
      : item_(item), parent_(parent),
        draft_index_(item->selected_index()),
        scroll_start_(0) {
    // Position the scroll window so the draft (currently-selected) item
    // is visible from the first frame. Visible rows = 3 if a preview
    // strip is drawn at the bottom (e.g. scale picker), 4 otherwise.
    const int total_lines = item->preview_fn() ? 3 : 4;
    if (draft_index_ > total_lines - 1) {
      scroll_start_ = draft_index_ - (total_lines - 1);
    }
  }
  void Draw(FakeOled& oled) const override;
  void OnRotate(int delta) override;
  void OnPress() override;
 private:
  SingleSelectItem* item_;
  MenuListView*     parent_;
  int               draft_index_;
  int               scroll_start_;
};

class GridSelectEditView : public View {
 public:
  GridSelectEditView(GridSelectItem* item, MenuListView* parent)
      : item_(item), parent_(parent), draft_index_(item->selected_index()) {}
  void Draw(FakeOled& oled) const override;
  void OnRotate(int delta) override;
  void OnPress() override;
 private:
  GridSelectItem* item_;
  MenuListView*   parent_;
  int             draft_index_;
};

// kMaxSteps-cell grid editor for a StepLockItem. Rotate moves the
// cursor over the 8x4 step grid (auto-densifies vs the legacy 8x2 when
// step count grows past 16); press toggles the lock at the cursor and
// commits live (so the parent menu's commit callback fires per toggle);
// long-press exits via the default View::OnLongPress.
class StepLockEditView : public View {
 public:
  StepLockEditView(StepLockItem* item, MenuListView* parent)
      : item_(item), parent_(parent), draft_mask_(item->mask()) {}
  void Draw(FakeOled& oled) const override;
  void OnRotate(int delta) override;
  void OnPress() override;
 private:
  StepLockItem* item_;
  MenuListView* parent_;
  uint32_t      draft_mask_;
  int           cursor_ = 0;
};

}  // namespace seq
