// Copyright 2026 The Helium Authors
// You can use, redistribute, and/or modify this source code under
// the terms of the GPL-3.0 license that can be found in the LICENSE file.

#include "chrome/browser/ui/views/helium/zen_mode_controller.h"

#include "base/i18n/rtl.h"
#include "chrome/app/chrome_command_ids.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/animation/browser_animation_controller.h"
#include "chrome/browser/ui/browser_command_controller.h"
#include "chrome/browser/ui/helium/helium_layout_state_controller.h"
#include "chrome/browser/ui/tabs/vertical_tab_strip_state_controller.h"
#include "chrome/browser/ui/toasts/toast_view.h"
#include "chrome/browser/ui/views/animations/tab_strip_animations.h"
#include "chrome/browser/ui/views/frame/browser_frame_view.h"
#include "chrome/browser/ui/views/frame/browser_view.h"
#include "chrome/browser/ui/views/frame/multi_contents_view.h"
#include "chrome/browser/ui/views/frame/top_container_view.h"
#include "chrome/browser/ui/views/frame/vertical_tab_strip_region_view.h"
#include "chrome/browser/ui/views/location_bar/location_bar_view.h"
#include "chrome/browser/ui/views/side_panel/side_panel.h"
#include "chrome/browser/ui/views/toolbar/app_menu_control.h"
#include "chrome/browser/ui/views/toolbar/toolbar_view.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_service.h"
#include "ui/display/screen.h"
#include "ui/gfx/animation/animation_container.h"
#include "ui/views/bubble/bubble_dialog_delegate_view.h"
#include "ui/views/controls/webview/webview.h"
#include "ui/views/event_monitor.h"
#include "ui/events/keycodes/keyboard_codes.h"
#include "ui/views/view_class_properties.h"

#if BUILDFLAG(IS_MAC)
#include "chrome/browser/ui/fullscreen_util_mac.h"
#endif

namespace {
constexpr int kRevealTriggerThickness = 6;
constexpr int kDragRevealTriggerThickness = 16;
constexpr int kChromeHoverLeeway = 8;
constexpr base::TimeDelta kRevealAnimationDuration = base::Milliseconds(200);
constexpr base::TimeDelta kCursorExitGracePeriod = base::Milliseconds(3000);
constexpr base::TimeDelta kHoverExitGracePeriod = base::Milliseconds(150);

}  // namespace

ZenModeController::ZenModeController(BrowserView& view)
    : views::AnimationDelegateViews(&view),
      view_(view),
      top_chrome_animation_(this),
      side_chrome_animation_(this) {
  // AnimationDelegateViews drives a single container from the compositor, so
  // both reveal animations share one to tick at the display's refresh rate.
  auto animation_container = base::MakeRefCounted<gfx::AnimationContainer>();

  for (auto* animation : {&top_chrome_animation_, &side_chrome_animation_}) {
    animation->SetContainer(animation_container.get());
    animation->SetSlideDuration(
        gfx::Animation::RichAnimationDuration(kRevealAnimationDuration));
    animation->SetTweenType(gfx::Tween::FAST_OUT_SLOW_IN_3);
    animation->Reset(1);
  }

  registrar_.Init(view.GetProfile()->GetPrefs());
  registrar_.Add(
      prefs::kHeliumZenModeSidebarPinned,
      base::BindRepeating(&ZenModeController::OnSideChromePinnedPrefChanged,
                          base::Unretained(this)));
  registrar_.Add(
      prefs::kHeliumZenModeTopChromePinned,
      base::BindRepeating(&ZenModeController::OnTopChromePinnedPrefChanged,
                          base::Unretained(this)));
}

ZenModeController::~ZenModeController() = default;

ZenModeState ZenModeController::GetState() const {
  return {.enabled = IsEnabled(),
          .top_pinned = IsTopChromePinned(),
          .side_pinned = IsSideChromePinned(),
          .top_chrome_ratio = GetTopChromeRevealRatio(),
          .side_chrome_ratio = GetSideChromeRevealRatio()};
}

void ZenModeController::AddedToWidget(AppMenuControl* app_menu) {
  if (app_menu) {
    app_menu_control_observation_.Observe(app_menu);
  }

  if (auto* fm = view_->GetFocusManager(); fm && !observing_focus_) {
    fm->AddFocusChangeListener(this);
    observing_focus_ = true;
  }
  tab_dragging_subscription_ =
      view_->browser_widget()->RegisterTabDraggingStatusChanged(
          base::IgnoreArgs<bool>(
              base::BindRepeating(&ZenModeController::OnTabDragStateChanged,
                                  base::Unretained(this))));
}

void ZenModeController::RemovedFromWidget() {
  if (observing_focus_) {
    if (auto* fm = view_->GetFocusManager()) {
      fm->RemoveFocusChangeListener(this);
    }
    observing_focus_ = false;
  }
  event_monitor_.reset();
  app_menu_control_observation_.Reset();
  tab_dragging_subscription_ = {};
}

void ZenModeController::OnFullscreenStateChanging() {
#if BUILDFLAG(IS_MAC)
  reveal_paused_ = true;
  cursor_exit_timer_.Stop();
#endif
}

void ZenModeController::OnFullscreenStateChanged() {
#if BUILDFLAG(IS_MAC)
  reveal_paused_ = false;
  last_cursor_.reset();
#endif
  UpdateState();
}

void ZenModeController::OnWindowDeactivated() {
  side_peek_timer_.Stop();
  side_peek_waiting_for_ctrl_release_ = false;
  side_peek_pinned_open_ = false;
  top_peek_pinned_open_ = false;
  if (HasOpenBubbleFromTopContainer()) {
    UpdateReveal(/*reveal_top=*/true, /*reveal_side=*/false);
    return;
  }
  top_peek_timer_.Stop();
  // Short delay so extension/profile popup bubbles become visible before
  // UpdateReveal checks HasOpenBubbleFromTopContainer().
  StartCollapseTimer(base::Milliseconds(200));
}

float ZenModeController::GetTopChromeRevealRatio() const {
  if (!enabled_) {
    return 1.f;
  }

  return top_chrome_animation_.GetCurrentValue();
}

float ZenModeController::GetSideChromeRevealRatio() const {
  if (!enabled_) {
    return 1.f;
  }

  if (!view_->ShouldDrawVerticalTabStrip()) {
    return 0.f;
  }

  return side_chrome_animation_.GetCurrentValue();
}

bool ZenModeController::IsSideChromePinned() const {
  return enabled_ && view_->GetProfile()->GetPrefs()->GetBoolean(
                         prefs::kHeliumZenModeSidebarPinned);
}

bool ZenModeController::IsTopChromePinned() const {
  return enabled_ && view_->GetProfile()->GetPrefs()->GetBoolean(
                         prefs::kHeliumZenModeTopChromePinned);
}

bool ZenModeController::IsTopChromeShowing() const {
  return top_chrome_animation_.IsShowing() ||
         top_chrome_animation_.GetCurrentValue() > 0.0f;
}

bool ZenModeController::IsTopChromeHoverEnabled() const {
  return view_->GetProfile()->GetPrefs()->GetBoolean(
      prefs::kHeliumZenModeTopChromeHover);
}

bool ZenModeController::IsSidebarHoverEnabled() const {
  return view_->GetProfile()->GetPrefs()->GetBoolean(
      prefs::kHeliumZenModeSidebarHover);
}

base::TimeDelta ZenModeController::GetTopChromeHideDelay() const {
  const int ms = view_->GetProfile()->GetPrefs()->GetInteger(
      prefs::kHeliumZenModeTopChromeHideDelayMs);
  return base::Milliseconds(ms <= 0 ? 0 : std::max(250, ms));
}

base::TimeDelta ZenModeController::GetSidebarHideDelay() const {
  const int ms = view_->GetProfile()->GetPrefs()->GetInteger(
      prefs::kHeliumZenModeSidebarHideDelayMs);
  return base::Milliseconds(ms <= 0 ? 0 : std::max(250, ms));
}

void ZenModeController::ToggleSideChrome() {
  if (!IsEnabled() || !view_->ShouldDrawVerticalTabStrip()) {
    return;
  }

  const bool was_pinned = IsSideChromePinned();
  view_->GetProfile()->GetPrefs()->SetBoolean(
      prefs::kHeliumZenModeSidebarPinned, !was_pinned);
}

void ZenModeController::ToggleTopChrome() {
  if (!IsEnabled()) {
    return;
  }

  const bool was_pinned = IsTopChromePinned();
  view_->GetProfile()->GetPrefs()->SetBoolean(
      prefs::kHeliumZenModeTopChromePinned, !was_pinned);
}

void ZenModeController::PeekSideChrome() {
  if (!IsEnabled() || !view_->ShouldDrawVerticalTabStrip() ||
      IsSideChromePinned()) {
    return;
  }

  if (side_peek_timer_.IsRunning() || side_peek_waiting_for_ctrl_release_ ||
      side_peek_pinned_open_) {
    side_peek_timer_.Stop();
    side_peek_waiting_for_ctrl_release_ = false;
    side_peek_pinned_open_ = false;
    UpdateReveal(top_chrome_animation_.IsShowing(), /*reveal_side=*/false);
    return;
  }

  cursor_exit_timer_.Stop();
  const base::TimeDelta delay = GetSidebarHideDelay();
  if (delay.is_zero()) {
    side_peek_pinned_open_ = true;
  } else {
    side_peek_timer_.Start(FROM_HERE, delay,
                           base::BindOnce(&ZenModeController::OnSidePeekTimeout,
                                          base::Unretained(this)));
  }
  UpdateReveal(top_chrome_animation_.IsShowing(), /*reveal_side=*/true);
}

void ZenModeController::PeekSideChromeForTabSwitch() {
  if (!IsEnabled() || !view_->ShouldDrawVerticalTabStrip() ||
      IsSideChromePinned() ||
      !view_->GetProfile()->GetPrefs()->GetBoolean(
          prefs::kHeliumZenModeSidebarPeekOnTabSwitch)) {
    return;
  }
  cursor_exit_timer_.Stop();
  side_peek_timer_.Stop();
  side_peek_pinned_open_ = false;
  side_peek_waiting_for_ctrl_release_ = true;
  UpdateReveal(top_chrome_animation_.IsShowing(), /*reveal_side=*/true);
}

void ZenModeController::OnTabSwitchControlReleased() {
  if (!side_peek_waiting_for_ctrl_release_) {
    return;
  }
  side_peek_waiting_for_ctrl_release_ = false;
  const base::TimeDelta delay = GetSidebarHideDelay();
  if (delay.is_zero()) {
    side_peek_timer_.Stop();
    cursor_exit_timer_.Stop();
    gfx::Point cursor;
    const bool keep_side = IsSidebarHoverEnabled() &&
                           GetCursorLocationInBrowserView(&cursor) &&
                           IsPointInSideChromeBounds(cursor);
    UpdateReveal(top_chrome_animation_.IsShowing(), /*reveal_side=*/keep_side);
  } else {
    side_peek_timer_.Start(FROM_HERE, delay,
                           base::BindOnce(&ZenModeController::OnSidePeekTimeout,
                                          base::Unretained(this)));
  }
}

void ZenModeController::OnSidePeekTimeout() {
  UpdateRevealFromCursor();
}

void ZenModeController::RevealTopChromeAnimated() {
  if (!enabled_) {
    return;
  }
  cursor_exit_timer_.Stop();
  const base::TimeDelta delay = GetTopChromeHideDelay();
  if (delay.is_zero()) {
    top_peek_timer_.Stop();
    top_peek_pinned_open_ = true;
  } else {
    top_peek_pinned_open_ = false;
    top_peek_timer_.Start(FROM_HERE, delay,
                          base::BindOnce(&ZenModeController::OnTopPeekTimeout,
                                         base::Unretained(this)));
  }
  if (!top_chrome_animation_.IsShowing()) {
    top_chrome_animation_.Show();
    if (view_->toolbar()) {
      view_->toolbar()->AbortToolbarContainerAnimationsForZenReveal();
    }
  }
  UpdateTopChromeLayout();
  view_->DeprecatedLayoutImmediately();
}

void ZenModeController::HideTopChromePeek() {
  if (!enabled_ || IsTopChromePinned()) {
    return;
  }
  top_peek_timer_.Stop();
  top_peek_pinned_open_ = false;
  cursor_exit_timer_.Stop();
  if (top_chrome_animation_.IsShowing()) {
    top_chrome_animation_.Hide();
  }
}

void ZenModeController::OnTopPeekTimeout() {
  UpdateRevealFromCursor();
}

void ZenModeController::OnDidChangeFocus(views::View* focused_before,
                                         views::View* focused_now) {
  if (!enabled_ || IsTopChromePinned() || !view_->toolbar() ||
      !view_->toolbar()->location_bar_view()) {
    return;
  }
  auto* loc = view_->toolbar()->location_bar_view();
  const bool was_in_omnibox = focused_before && loc->Contains(focused_before);
  const bool now_in_omnibox = focused_now && loc->Contains(focused_now);
  const bool now_in_top_container =
      focused_now && view_->top_container() &&
      view_->top_container()->Contains(focused_now);
  // When focused_now is null, focus is moving to a popup/bubble widget or
  // another window; let OnWindowDeactivated() decide after its grace timer
  // so extension popups (uBlock, Bitwarden, Surfshark) never flicker.
  if (was_in_omnibox && focused_now && !now_in_omnibox &&
      !now_in_top_container) {
    top_peek_timer_.Stop();
    top_peek_pinned_open_ = false;
    UpdateReveal(/*reveal_top=*/false, side_chrome_animation_.IsShowing());
  }
}

void ZenModeController::OnSideChromePinnedPrefChanged() {
  if (!enabled_) {
    return;
  }

  UpdateTabStripCollapse();
  if (IsSideChromePinned()) {
    side_chrome_animation_.Reset(1);
  } else {
    // Unpinning hides the sidebar right away unless the cursor is over it.
    gfx::Point cursor;
    if (!GetCursorLocationInBrowserView(&cursor) ||
        (!IsPointInSideTrigger(cursor, kRevealTriggerThickness) &&
         !IsPointInSideChromeBounds(cursor))) {
      side_chrome_animation_.Reset(0);
    }

    UpdateRevealFromCursor();
  }

  UpdatePinnedChromeLayout();
}

void ZenModeController::OnTopChromePinnedPrefChanged() {
  if (!enabled_) {
    return;
  }

  if (IsTopChromePinned()) {
    RevealTopChromeImmediately();
  } else {
    UpdateRevealFromCursor();
  }

  UpdatePinnedChromeLayout();
}

void ZenModeController::UpdatePinnedChromeLayout() {
  if (view_->vertical_tab_strip_region_view_) {
    view_->vertical_tab_strip_region_view_->UpdateInteriorMargin();
  }

  if (view_->multi_contents_view()) {
    view_->multi_contents_view()->MaybeUpdateContentsBorderAndOverlay();
  }

  UpdateCollapseButtonVisibility();
  view_->InvalidateLayout();
}

// Unpinned sidebar floats in zen mode, so we make sure that VTS is usable
// in that state by uncollapsing it while it floats. It collapses again once
// the sidebar is pinned or zen mode is turned off.
void ZenModeController::UpdateTabStripCollapse() {
  // Collapse requests only take effect while the tab strip exists.
  auto* controller =
      tabs::VerticalTabStripStateController::From(view_->browser());
  if (!controller || !view_->vertical_tab_strip_region_view_ ||
      !view_->vertical_tab_strip_region_view_->GetTabStripView()) {
    return;
  }

  const bool floating =
      enabled_ && !IsSideChromePinned() && view_->ShouldDrawVerticalTabStrip();
  if (floating == uncollapsed_tab_strip_) {
    return;
  }

  // An expanded tab strip can float as it is.
  const bool expanded = controller->GetCollapseState() ==
                        tabs::VerticalTabStripCollapseState::kExpanded;
  if (floating && expanded) {
    return;
  }

  uncollapsed_tab_strip_ = floating;
  auto* animations = BrowserAnimationController::From(view_->browser());
  if (floating) {
    // Otherwise, the hover expansion comes back once the tab strip collapses.
    animations->Reset(TabStripAnimations::kVerticalTabStrip,
                      TabStripAnimations::kCollapseOnHover);
  }

  controller->RequestCollapse(!floating);
  animations->Reset(TabStripAnimations::kVerticalTabStrip);
}

void ZenModeController::UpdateState() {
  const bool mode_enabled = IsEnabled();
  UpdateEventMonitor(mode_enabled);

  if (enabled_ == mode_enabled) {
    if (enabled_) {
      UpdateRevealFromCursor();
    }

    UpdateCollapseButtonVisibility();
    return;
  }

  enabled_ = mode_enabled;
  auto* command_controller =
      chrome::BrowserCommandController::From(view_->browser());
  command_controller->UpdateCommandEnabled(IDC_TOGGLE_ZEN_MODE_TOP_CHROME_PIN,
                                           mode_enabled);
  command_controller->UpdateCommandEnabled(IDC_PEEK_ZEN_MODE_SIDEBAR,
                                           mode_enabled);
  if (!enabled_) {
    side_peek_timer_.Stop();
    top_peek_timer_.Stop();
  }

  if (enabled_) {
    // When entering zen mode with pinned chrome, snap that chrome fully shown.
    // Unpinned chrome should slide out from its current position.
    if (IsSideChromePinned()) {
      side_chrome_animation_.Reset(1);
    }

    if (IsTopChromePinned()) {
      top_chrome_animation_.Reset(1);
    }

    UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
  }

  UpdateTabStripCollapse();
  UpdateCollapseButtonVisibility();

  if (!enabled_) {
    if (auto* frame_view = view_->GetFrameView()) {
      frame_view->SetCaptionButtonsOpacity(1.0f);
    }

    if (!top_chrome_animation_.IsShowing()) {
      top_chrome_animation_.Show();
    }

    if (!side_chrome_animation_.IsShowing()) {
      side_chrome_animation_.Show();
    }
  }

  if (enabled_ && !IsTopChromePinned() && view_->top_container() &&
      view_->top_container()->parent() == &view_.get()) {
    view_->ReorderChildView(view_->top_container(),
                            view_->children().size() - 1);
  }

  if (view_->multi_contents_view()) {
    view_->multi_contents_view()->MaybeUpdateContentsBorderAndOverlay();
  }
}

void ZenModeController::UpdateEventMonitor(bool enabled) {
  if (!enabled) {
    event_monitor_.reset();
    return;
  }

  if (!event_monitor_) {
    event_monitor_ = views::EventMonitor::CreateWindowMonitor(
        this, view_->GetWidget()->GetNativeWindow(),
        {ui::EventType::kMouseMoved, ui::EventType::kMouseExited,
         ui::EventType::kKeyPressed, ui::EventType::kKeyReleased});
  }
}

void ZenModeController::StartCollapseTimer(base::TimeDelta delay) {
  if (reveal_paused_ || cursor_exit_timer_.IsRunning()) {
    return;
  }

  cursor_exit_timer_.Start(
      FROM_HERE, delay,
      base::BindOnce(&ZenModeController::UpdateReveal, base::Unretained(this),
                     /*reveal_top=*/false, /*reveal_side=*/false));
}

bool ZenModeController::IsLeavingSideGap(const gfx::Point& previous_point,
                                         const gfx::Point& point) const {
  if (!side_chrome_animation_.IsShowing() || IsSideChromePinned() ||
      !view_->vertical_tab_strip_region_view_ ||
      !view_->vertical_tab_strip_region_view_->parent()) {
    return false;
  }

  const gfx::Rect vts_bounds = views::View::ConvertRectToTarget(
      view_->vertical_tab_strip_region_view_->parent(), &view_.get(),
      view_->vertical_tab_strip_region_view_->GetMirroredBounds());
  if (IsSidebarOnRight()) {
    return previous_point.x() < vts_bounds.right() &&
           point.x() >= vts_bounds.right() && point.x() < view_->width();
  }

  return previous_point.x() >= vts_bounds.x() && point.x() >= 0 &&
         point.x() < vts_bounds.x();
}

void ZenModeController::UpdateRevealFromCursor() {
  if (!enabled_ || reveal_paused_) {
    return;
  }

  gfx::Point cursor;
  // When the cursor leaves the window, start a timer before collapsing.
  // Brief cursor excursions outside the window shouldn't collapse
  // the chrome.
  gfx::Rect hover_bounds = view_->GetLocalBounds();
  hover_bounds.Outset(gfx::Outsets::VH(0, kRevealTriggerThickness));
  if (!GetCursorLocationInBrowserView(&cursor) ||
      !hover_bounds.Contains(cursor)) {
    last_cursor_.reset();
    StartCollapseTimer(kCursorExitGracePeriod);
    return;
  }

  UpdateRevealForPoint(cursor, kRevealTriggerThickness);
}

void ZenModeController::UpdateRevealForPoint(const gfx::Point& point,
                                             int trigger_thickness) {
  if (!enabled_) {
    return;
  }

  const std::optional<gfx::Point> previous_cursor = last_cursor_;
  last_cursor_ = point;

  const bool in_top_trigger = IsPointInTopTrigger(point, trigger_thickness);
  const bool in_top_chrome = IsPointInTopChromeBounds(point);
  const bool reveal_top = (IsTopChromeHoverEnabled() && in_top_trigger) ||
                          (top_chrome_animation_.IsShowing() && in_top_chrome);

  // Top bar takes precedence: don't reveal side chrome when the cursor
  // is in the top trigger zone or over the revealed top chrome.
  const bool in_side_trigger = IsPointInSideTrigger(point, trigger_thickness);
  const bool in_side_chrome = IsPointInSideChromeBounds(point);
  const bool moving_out_through_side_gap =
      previous_cursor && IsLeavingSideGap(*previous_cursor, point);
  const bool reveal_side = !reveal_top && !moving_out_through_side_gap &&
                           ((IsSidebarHoverEnabled() && in_side_trigger) ||
                            (side_chrome_animation_.IsShowing() && in_side_chrome));

  // Defer the collapse briefly so quick excursions don't cause the
  // chrome to snap closed.
  if (!reveal_top && !reveal_side) {
    StartCollapseTimer(kHoverExitGracePeriod);
    return;
  }

  cursor_exit_timer_.Stop();
  UpdateReveal(reveal_top, reveal_side);
}

void ZenModeController::UpdateRevealForDrag(const gfx::Point& point) {
  // The window edges don't get drag events, so drags use a wider trigger.
  UpdateRevealForPoint(point, kDragRevealTriggerThickness);
}

void ZenModeController::OnDragExited() {
  if (!enabled_ || !last_cursor_) {
    return;
  }

  // Moving onto another drop target in the window exits too, so only let the
  // chrome go if the drag was last seen at the side edge, on its way out. The
  // top chrome has drop targets of its own that the drag may have moved onto.
  const gfx::Point& last = *last_cursor_;
  if (!IsPointInSideTrigger(last, kDragRevealTriggerThickness) ||
      IsPointInTopTrigger(last, kDragRevealTriggerThickness) ||
      IsPointInTopChromeBounds(last)) {
    return;
  }

  last_cursor_.reset();
  StartCollapseTimer(kCursorExitGracePeriod);
}

void ZenModeController::OnTabDragLeft() {
  if (!enabled_) {
    return;
  }

  last_cursor_.reset();
  StartCollapseTimer(kCursorExitGracePeriod);
}

void ZenModeController::OnTabDragStateChanged() {
  // Another window may now cover this one where the tab was dropped.
  if (view_->IsActive() || display::Screen::Get()->IsWindowUnderCursor(
                               view_->GetWidget()->GetNativeWindow())) {
    UpdateRevealFromCursor();
  } else {
    OnTabDragLeft();
  }
}

bool ZenModeController::IsSidebarFloatingOnSide(bool right_aligned) const {
  return enabled_ && !IsSideChromePinned() &&
         view_->ShouldDrawVerticalTabStrip() &&
         view_->IsVerticalTabStripRightAligned() == right_aligned;
}

void ZenModeController::UpdateReveal(bool reveal_top, bool reveal_side) {
  if (!enabled_ || reveal_paused_) {
    return;
  }

  if (!view_->ShouldDrawVerticalTabStrip()) {
    reveal_side = false;
  }

  // Keep the floating sidebar / top bar visible while a keyboard peek is active.
  if ((side_peek_timer_.IsRunning() || side_peek_waiting_for_ctrl_release_ ||
       side_peek_pinned_open_) &&
      view_->ShouldDrawVerticalTabStrip()) {
    reveal_side = true;
  }
  if (top_peek_timer_.IsRunning() || top_peek_pinned_open_) {
    reveal_top = true;
  }

  // Pinned VTS stays visible regardless of cursor position.
  if (IsSideChromePinned()) {
    reveal_side = true;
  }

  // Pinned top chrome stays visible regardless of cursor position.
  if (IsTopChromePinned()) {
    reveal_top = true;
  }

  // Keep the tabs visible while they're being dragged, so that they can be
  // dropped back into the tab strip.
  if (view_->browser_widget() &&
      view_->browser_widget()->tab_drag_kind() != TabDragKind::kNone) {
    if (view_->ShouldDrawVerticalTabStrip()) {
      reveal_side = true;
    } else {
      reveal_top = true;
    }
  }

  // Keep the top chrome visible while the omnibox is focused.
  const bool omnibox_focused =
      view_->toolbar() && view_->toolbar()->location_bar_view() &&
      view_->toolbar()->location_bar_view()->HasFocus();
  if (omnibox_focused) {
    reveal_top = true;
  }

  // Keep the top chrome visible while a bubble/popup anchored inside the top
  // container or a side panel is open.
  if (!reveal_top && HasOpenBubbleFromTopContainer()) {
    reveal_top = true;
  }

  // Menus are not BubbleDialogDelegate widgets, so handle the app menu
  // explicitly.
  if (!reveal_top) {
    const auto* app_menu_control = app_menu_control_observation_.GetSource();
    if (app_menu_control && app_menu_control->IsMenuShowing()) {
      reveal_top = true;
    }
  }

  if (reveal_top) {
    if (!top_chrome_animation_.IsShowing()) {
      top_chrome_animation_.Show();
      if (view_->toolbar()) {
        view_->toolbar()->AbortToolbarContainerAnimationsForZenReveal();
      }
    }
  } else if (top_chrome_animation_.IsShowing()) {
    top_chrome_animation_.Hide();
  }

  if (reveal_side) {
    if (!side_chrome_animation_.IsShowing()) {
      side_chrome_animation_.Show();
    }
  } else if (side_chrome_animation_.IsShowing()) {
    side_chrome_animation_.Hide();
  }
}

void ZenModeController::RevealTopChromeImmediately() {
  if (!enabled_) {
    return;
  }

  top_chrome_animation_.Reset(1);
  UpdateTopChromeLayout();
  view_->DeprecatedLayoutImmediately();
}

void ZenModeController::UpdateTopChromeLayout() {
  if (view_->vertical_tab_strip_region_view_) {
    view_->vertical_tab_strip_region_view_->UpdateInteriorMargin();
  }

  if (view_->multi_contents_view()) {
    view_->multi_contents_view()->MaybeUpdateBorderForZenReveal();
  }

  view_->InvalidateLayout();
  if (auto* frame_view = view_->GetFrameView()) {
    frame_view->SetCaptionButtonsOpacity(GetTopChromeRevealRatio());
  }
}

bool ZenModeController::IsEnabled() const {
  auto* controller = HeliumLayoutStateController::From(view_->browser());
  bool allow_fullscreen = false;
#if BUILDFLAG(IS_MAC)
  allow_fullscreen = !fullscreen_utils::IsInContentFullscreen(view_->browser());
#endif
  return controller && controller->IsZenModeEnabled() &&
         view_->GetIsNormalType() && view_->GetSupportsTabStrip() &&
         view_->GetWidget() && (!view_->IsFullscreen() || allow_fullscreen);
}

void ZenModeController::UpdateCollapseButtonVisibility() {
  if (view_->toolbar()) {
    view_->toolbar()->UpdateVerticalTabsCollapseButton();
  }
}

bool ZenModeController::IsPointInTopTrigger(const gfx::Point& point,
                                            int thickness) const {
  return point.y() >= 0 && point.y() < thickness;
}

bool ZenModeController::IsPointInSideTrigger(const gfx::Point& point,
                                             int thickness) const {
  if (!view_->ShouldDrawVerticalTabStrip()) {
    return false;
  }

  if (IsSidebarOnRight()) {
    return point.x() >= view_->width() - thickness;
  }

  return point.x() < thickness;
}

bool ZenModeController::IsSidebarOnRight() const {
  // The alignment is logical, while points here are physical.
  return view_->IsVerticalTabStripRightAligned() != base::i18n::IsRTL();
}

namespace {

bool IsOpenBubbleAnchoredInViewSubtree(views::Widget* widget,
                                       const views::View* anchor_root) {
  if (!widget || widget->IsClosed() || !widget->IsVisible()) {
    return false;
  }

  views::WidgetDelegate* widget_delegate = widget->widget_delegate();
  if (!widget_delegate) {
    return false;
  }

  auto* bubble_delegate = widget_delegate->AsBubbleDialogDelegate();
  if (!bubble_delegate) {
    return false;
  }

  // Toasts are anchored to the top container, but since they're passive
  // notifications, such as link copy success, we ignore them.
  views::View* contents_view = bubble_delegate->GetContentsView();
  if (contents_view &&
      contents_view->GetProperty(views::kElementIdentifierKey) ==
          toasts::ToastView::kToastViewId) {
    return false;
  }

  views::View* anchor_view = bubble_delegate->GetAnchorView();
  return anchor_view && anchor_root->Contains(anchor_view);
}

}  // namespace

bool ZenModeController::HasOpenBubbleFromTopContainer() const {
  // Do not pin the floating top bar open just because a side panel
  // (e.g. Claude extension) is open.
  if (!view_->top_container() || !view_->GetWidget()) {
    return false;
  }

  for (views::Widget* widget :
       views::Widget::GetAllOwnedWidgets(view_->GetWidget()->GetNativeView())) {
    if (IsOpenBubbleAnchoredInViewSubtree(widget, view_->top_container())) {
      return true;
    }
  }

  return false;
}

void ZenModeController::AppMenuShown() {
  if (enabled_) {
    UpdateReveal(/*reveal_top=*/true, /*reveal_side=*/false);
  }
}

void ZenModeController::AppMenuClosed() {
  if (enabled_) {
    UpdateRevealFromCursor();
  }
}

bool ZenModeController::IsPointInTopChromeBounds(
    const gfx::Point& point) const {
  if (!view_->top_container() || !view_->top_container()->parent()) {
    return false;
  }

  gfx::Rect bounds = views::View::ConvertRectToTarget(
      view_->top_container()->parent(), &view_.get(),
      view_->top_container()->bounds());
  // Extend the hit region to always include the full area from the top of
  // the window to below the top container.  The top container's y-position
  // changes during animation, so a fixed leeway above it would cause the
  // cursor to flicker in and out of the region.
  bounds.set_height(bounds.bottom() + kChromeHoverLeeway);
  bounds.set_y(0);
  bounds.Inset(gfx::Insets::VH(0, -kChromeHoverLeeway));
  return bounds.Contains(point);
}

bool ZenModeController::IsPointInSideChromeBounds(
    const gfx::Point& point) const {
  if (!view_->vertical_tab_strip_region_view_ ||
      !view_->vertical_tab_strip_region_view_->parent()) {
    return false;
  }

  gfx::Rect bounds = views::View::ConvertRectToTarget(
      view_->vertical_tab_strip_region_view_->parent(), &view_.get(),
      view_->vertical_tab_strip_region_view_->GetMirroredBounds());
  bounds.Outset(gfx::Outsets::VH(kChromeHoverLeeway, kChromeHoverLeeway));
  return bounds.Contains(point);
}

bool ZenModeController::GetCursorLocationInBrowserView(
    gfx::Point* cursor_location) const {
  if (!event_monitor_) {
    return false;
  }
  *cursor_location = event_monitor_->GetLastMouseLocation();
  views::View::ConvertPointFromScreen(&view_.get(), cursor_location);
  return true;
}
void ZenModeController::OnEvent(const ui::Event& event) {
  if (event.type() == ui::EventType::kKeyReleased) {
    if (side_peek_waiting_for_ctrl_release_) {
      const ui::KeyboardCode code = event.AsKeyEvent()->key_code();
      if (code == ui::VKEY_CONTROL || code == ui::VKEY_LCONTROL ||
          code == ui::VKEY_RCONTROL || !event.IsControlDown()) {
        OnTabSwitchControlReleased();
      }
    }
    return;
  }
  if (event.type() == ui::EventType::kKeyPressed) {
    if (side_peek_waiting_for_ctrl_release_ && !event.IsControlDown()) {
      OnTabSwitchControlReleased();
    }
    if (enabled_ && event.AsKeyEvent()->key_code() == ui::VKEY_ESCAPE) {
      const bool top_open = !IsTopChromePinned() && IsTopChromeShowing();
      const bool side_open = !IsSideChromePinned() &&
                             (side_chrome_animation_.IsShowing() ||
                              side_chrome_animation_.GetCurrentValue() > 0.0f);
      if (top_open) {
        HideTopChromePeek();
        if (view_->toolbar() && view_->toolbar()->location_bar_view() &&
            view_->toolbar()->location_bar_view()->HasFocus()) {
          if (auto* wc = view_->GetActiveWebContents()) {
            wc->Focus();
          }
        }
      }
      if (side_open) {
        side_peek_timer_.Stop();
        side_peek_waiting_for_ctrl_release_ = false;
        side_peek_pinned_open_ = false;
        cursor_exit_timer_.Stop();
        if (side_chrome_animation_.IsShowing()) {
          side_chrome_animation_.Hide();
        }
      }
    }
    return;
  }
  if (!enabled_ || !event.IsMouseEvent()) {
    return;
  }
  if (side_peek_waiting_for_ctrl_release_ && !event.IsControlDown()) {
    OnTabSwitchControlReleased();
  }

  // Mouse exit events can also come from internal view transitions. Only use
  // the longer window-exit grace period after confirming the cursor left the
  // BrowserView bounds.
  if (event.type() == ui::EventType::kMouseExited) {
    gfx::Point cursor;
    if (GetCursorLocationInBrowserView(&cursor) &&
        view_->GetLocalBounds().Contains(cursor)) {
      UpdateRevealFromCursor();
      return;
    }
    last_cursor_.reset();
    StartCollapseTimer(kCursorExitGracePeriod);
    return;
  }

  UpdateRevealFromCursor();
}

void ZenModeController::AnimationProgressed(const gfx::Animation* animation) {
  if (animation == &top_chrome_animation_) {
    UpdateTopChromeLayout();
  } else {
    view_->InvalidateLayout();
  }
}

void ZenModeController::AnimationEnded(const gfx::Animation* animation) {
  AnimationProgressed(animation);
}

void ZenModeController::OnWebContentsDragUpdate(const gfx::PointF& point) {
  // In a split, `point` may be from either pane, so it's only trusted along
  // the top edge that side by side panes share. The top chrome takes
  // precedence there, so a misplaced x can't reveal the sidebar.
  const gfx::Point point_in_view = views::View::ConvertPointToTarget(
      view_->GetActiveContentsWebView(), &view_.get(),
      gfx::ToRoundedPoint(point));
  if (!view_->multi_contents_view()->IsInSplitView() ||
      (view_->multi_contents_view()->GetSplitLayout() ==
           split_tabs::SplitTabLayout::kSideBySide &&
       IsPointInTopTrigger(point_in_view, kDragRevealTriggerThickness))) {
    UpdateRevealForDrag(point_in_view);
  } else if (enabled_) {
    StartCollapseTimer(kHoverExitGracePeriod);
  }
}

void ZenModeController::OnThemeChanged() {
  // Theme changes may recreate caption buttons, resetting their opacity.
  // Reapply zen mode state so buttons stay hidden during zen mode.
  if (enabled_) {
    if (auto* frame_view = view_->GetFrameView()) {
      frame_view->SetCaptionButtonsOpacity(GetTopChromeRevealRatio());
    }
  }
}
