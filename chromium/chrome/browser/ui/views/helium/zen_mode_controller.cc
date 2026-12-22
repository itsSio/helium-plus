// Copyright 2026 The Helium Authors
// You can use, redistribute, and/or modify this source code under
// the terms of the GPL-3.0 license that can be found in the LICENSE file.

#include "chrome/browser/ui/views/helium/zen_mode_controller.h"

#include "base/i18n/rtl.h"
#include <cstdlib>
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
#include "ui/views/view_class_properties.h"

#if BUILDFLAG(IS_MAC)
#include "chrome/browser/ui/fullscreen_util_mac.h"
#endif

namespace {
constexpr int kRevealTriggerThickness = 4;
constexpr int kDragRevealTriggerThickness = 16;
constexpr int kChromeHoverLeeway = 8;
constexpr int kSideDwellMaxMovementPx = 40;
constexpr base::TimeDelta kRevealAnimationDuration = base::Milliseconds(120);
constexpr base::TimeDelta kSideRevealDwellDelay = base::Milliseconds(0);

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

  tab_dragging_subscription_ =
      view_->browser_widget()->RegisterTabDraggingStatusChanged(
          base::IgnoreArgs<bool>(
              base::BindRepeating(&ZenModeController::OnTabDragStateChanged,
                                  base::Unretained(this))));
}

void ZenModeController::RemovedFromWidget() {
  CancelPendingSideReveal();
  event_monitor_.reset();
  app_menu_control_observation_.Reset();
  tab_dragging_subscription_ = {};
  last_cursor_.reset();
  suppress_side_reveal_from_gap_ = false;
}

void ZenModeController::OnFullscreenStateChanging() {
#if BUILDFLAG(IS_MAC)
  reveal_paused_ = true;
  CancelPendingSideReveal();
#endif
}

void ZenModeController::OnFullscreenStateChanged() {
#if BUILDFLAG(IS_MAC)
  reveal_paused_ = false;
  CancelPendingSideReveal();
  last_cursor_.reset();
  suppress_side_reveal_from_gap_ = false;
#endif
  UpdateState();
}

void ZenModeController::OnWindowDeactivated() {
  CancelPendingSideReveal();
  last_cursor_.reset();
  suppress_side_reveal_from_gap_ = false;
  UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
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

void ZenModeController::OnSideChromePinnedPrefChanged() {
  if (!enabled_) {
    return;
  }

  CancelPendingSideReveal();
  suppress_side_reveal_from_gap_ = false;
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
  chrome::BrowserCommandController::From(view_->browser())
      ->UpdateCommandEnabled(IDC_TOGGLE_ZEN_MODE_TOP_CHROME_PIN, mode_enabled);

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
    CancelPendingSideReveal();
    last_cursor_.reset();
    suppress_side_reveal_from_gap_ = false;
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
        {ui::EventType::kMouseMoved, ui::EventType::kMouseExited});
  }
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
  if (!GetCursorLocationInBrowserView(&cursor) ||
      !view_->GetLocalBounds().Contains(cursor)) {
    CancelPendingSideReveal();
    last_cursor_.reset();
    suppress_side_reveal_from_gap_ = false;
    UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
    return;
  }

  UpdateRevealForPoint(cursor, kRevealTriggerThickness);
}

void ZenModeController::CancelPendingSideReveal() {
  side_reveal_delay_timer_.Stop();
  side_dwell_anchor_.reset();
}

void ZenModeController::OnSideRevealDelayElapsed() {
  side_dwell_anchor_.reset();
  if (!enabled_ || reveal_paused_) {
    return;
  }

  gfx::Point cursor;
  if (!GetCursorLocationInBrowserView(&cursor) ||
      !view_->GetLocalBounds().Contains(cursor) ||
      !IsPointInSideTrigger(cursor, kRevealTriggerThickness) ||
      IsPointInTopTrigger(cursor, kRevealTriggerThickness) ||
      IsPointInTopChromeBounds(cursor)) {
    return;
  }

  UpdateRevealForPoint(cursor, kRevealTriggerThickness, /*immediate=*/true);
}

void ZenModeController::UpdateRevealForPoint(const gfx::Point& point,
                                             int trigger_thickness,
                                             bool immediate) {
  if (!enabled_) {
    return;
  }

  const std::optional<gfx::Point> previous_cursor = last_cursor_;
  last_cursor_ = point;

  const bool in_top_trigger = IsPointInTopTrigger(point, trigger_thickness);
  const bool in_top_chrome = IsPointInTopChromeBounds(point);
  const bool reveal_top = in_top_trigger || in_top_chrome;

  // Top bar takes precedence: don't reveal side chrome when the cursor
  // is in the top trigger zone or over the revealed top chrome.
  const bool in_side_trigger = IsPointInSideTrigger(point, trigger_thickness);
  // While the sidebar is still sliding in, require the cursor to stay strictly
  // on the edge trigger or inside the actual visible panel (zero leeway) so
  // moving off it immediately stops and retracts the animation (Zen behavior).
  const bool opening_side =
      side_chrome_animation_.is_animating() &&
      side_chrome_animation_.IsShowing() && !IsSideChromePinned();
  const bool in_side_chrome = opening_side
                                  ? IsPointInActualSideChromeBounds(point)
                                  : IsPointInSideChromeBounds(point);
  const bool moving_out_through_side_gap =
      previous_cursor && IsLeavingSideGap(*previous_cursor, point);
  if (moving_out_through_side_gap) {
    suppress_side_reveal_from_gap_ = true;
  } else if (suppress_side_reveal_from_gap_) {
    const bool moving_inward =
        previous_cursor &&
        (IsSidebarOnRight() ? point.x() < previous_cursor->x()
                            : point.x() > previous_cursor->x());
    if (!in_side_trigger && !in_side_chrome) {
      suppress_side_reveal_from_gap_ = false;
    } else if (moving_inward &&
               ((!side_chrome_animation_.IsShowing() &&
                 GetSideChromeRevealRatio() == 0.f) ||
                (!in_side_trigger && IsPointInActualSideChromeBounds(point)))) {
      suppress_side_reveal_from_gap_ = false;
    }
  }
  const bool wants_side = !reveal_top && !suppress_side_reveal_from_gap_ &&
                          (in_side_trigger || in_side_chrome);

  // Zen-style instant reveal: when dwell is 0ms, open immediately on edge
  // touch and cancel/retract the instant the cursor moves off.
  if (!kSideRevealDwellDelay.is_zero() && wants_side &&
      !side_chrome_animation_.IsShowing() && !IsSideChromePinned() &&
      !immediate) {
    if (!in_side_trigger) {
      CancelPendingSideReveal();
      UpdateReveal(reveal_top, /*reveal_side=*/false);
      return;
    }
    const bool moved_past_dwell_radius =
        !side_dwell_anchor_ ||
        std::abs(point.y() - side_dwell_anchor_->y()) >
            kSideDwellMaxMovementPx ||
        std::abs(point.x() - side_dwell_anchor_->x()) > kSideDwellMaxMovementPx;
    if (!side_reveal_delay_timer_.IsRunning() || moved_past_dwell_radius) {
      side_dwell_anchor_ = point;
      side_reveal_delay_timer_.Start(
          FROM_HERE, kSideRevealDwellDelay,
          base::BindOnce(&ZenModeController::OnSideRevealDelayElapsed,
                         base::Unretained(this)));
    }
    UpdateReveal(reveal_top, /*reveal_side=*/false);
    return;
  }

  CancelPendingSideReveal();
  UpdateReveal(reveal_top, wants_side);
}

void ZenModeController::UpdateRevealForDrag(const gfx::Point& point) {
  // The window edges don't get drag events, so drags use a wider trigger.
  UpdateRevealForPoint(point, kDragRevealTriggerThickness, /*immediate=*/true);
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

  CancelPendingSideReveal();
  last_cursor_.reset();
  suppress_side_reveal_from_gap_ = false;
  UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
}

void ZenModeController::OnTabDragLeft() {
  if (!enabled_) {
    return;
  }

  CancelPendingSideReveal();
  last_cursor_.reset();
  suppress_side_reveal_from_gap_ = false;
  UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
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
  return point.x() >= 0 && point.x() < view_->width() && point.y() >= 0 &&
         point.y() < thickness;
}

bool ZenModeController::IsPointInSideTrigger(const gfx::Point& point,
                                             int thickness) const {
  if (!view_->ShouldDrawVerticalTabStrip() || point.y() < 0 ||
      point.y() >= view_->height()) {
    return false;
  }

  if (IsSidebarOnRight()) {
    return point.x() >= 0 && point.x() >= view_->width() - thickness &&
           point.x() < view_->width();
  }

  return point.x() >= 0 && point.x() < thickness;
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

bool IsSidePanelOpen(const SidePanel* side_panel) {
  if (!side_panel) {
    return false;
  }

  switch (side_panel->state()) {
    case SidePanel::State::kOpening:
    case SidePanel::State::kOpen:
      return true;
    case SidePanel::State::kClosing:
    case SidePanel::State::kClosed:
      return false;
  }

  NOTREACHED();
}

}  // namespace

bool ZenModeController::HasOpenBubbleFromTopContainer() const {
  if (IsSidePanelOpen(view_->side_panel())) {
    return true;
  }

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
  if (!view_->top_container() || !view_->top_container()->GetVisible() ||
      !view_->top_container()->parent()) {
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
      !view_->vertical_tab_strip_region_view_->GetVisible() ||
      !view_->vertical_tab_strip_region_view_->parent()) {
    return false;
  }

  gfx::Rect bounds = views::View::ConvertRectToTarget(
      view_->vertical_tab_strip_region_view_->parent(), &view_.get(),
      view_->vertical_tab_strip_region_view_->GetMirroredBounds());
  bounds.Outset(gfx::Outsets::VH(kChromeHoverLeeway, kChromeHoverLeeway));
  return bounds.Contains(point);
}

bool ZenModeController::IsPointInActualSideChromeBounds(
    const gfx::Point& point) const {
  if (!view_->vertical_tab_strip_region_view_ ||
      !view_->vertical_tab_strip_region_view_->GetVisible() ||
      !view_->vertical_tab_strip_region_view_->parent()) {
    return false;
  }

  const gfx::Rect bounds = views::View::ConvertRectToTarget(
      view_->vertical_tab_strip_region_view_->parent(), &view_.get(),
      view_->vertical_tab_strip_region_view_->GetMirroredBounds());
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
  if (!enabled_ || !event.IsMouseEvent()) {
    return;
  }

  // Mouse exit events can also come from internal view transitions. Only
  // collapse immediately as a window exit after confirming the cursor left the
  // BrowserView bounds.
  if (event.type() == ui::EventType::kMouseExited) {
    gfx::Point cursor;
    if (GetCursorLocationInBrowserView(&cursor) &&
        view_->GetLocalBounds().Contains(cursor)) {
      UpdateRevealFromCursor();
      return;
    }
    CancelPendingSideReveal();
    last_cursor_.reset();
    suppress_side_reveal_from_gap_ = false;
    UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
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
    CancelPendingSideReveal();
    suppress_side_reveal_from_gap_ = false;
    UpdateReveal(/*reveal_top=*/false, /*reveal_side=*/false);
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
