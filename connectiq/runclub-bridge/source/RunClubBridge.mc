import Toybox.Application;
import Toybox.Application.Storage;
import Toybox.Communications;
import Toybox.Graphics;
import Toybox.Lang;
import Toybox.PersistedContent;
import Toybox.Time;
import Toybox.WatchUi;

// The bridge supplies the watch ID and hub credential. Neither is in the PRG.
const GOAL_URL = "https://runclub.bridge.invalid/weekly-goal";
const REFRESH_SECONDS = 21600; // six hours; no timer or background process
const BG = 0x10152b;
const BORDER = 0x7378bc;
const TEXT = 0xfff1d0;
const MUTED = 0xbfc8de;
const YELLOW = 0xffd447;
const CYAN = 0x39dfff;
const ORANGE = 0xff9d45;
const GREEN = 0x55d66b;

class RunClubBridgeApp extends Application.AppBase {
    function initialize() { AppBase.initialize(); }
    function getInitialView() {
        var view = new RunClubBridgeView();
        return [view, new RunClubBridgeDelegate(view)];
    }
    (:glance)
    function getGlanceView() { return [new RunClubBridgeGlance()]; }
}

(:glance)
class GoalStatus {
    var athlete = "";
    var color = "cyan";
    var units = "mi";
    var weekStart = "";
    var distance = 0.0;
    var goal = null;
    var paceGoal = null;
    var fictional = false;
    var updated = 0;
    var attempted = 0;
    var cached = false;
    var loading = false;
    var error = "";

    function initialize() {
        var saved = Storage.getValue("weekly_goal");
        if (saved instanceof Lang.Array && (saved.size() == 8 || saved.size() == 9) &&
            saved[0] instanceof Lang.String && saved[3] instanceof Lang.String) {
            athlete = saved[0]; color = saved[1]; units = saved[2]; weekStart = saved[3];
            distance = saved[4]; goal = saved[5];
            paceGoal = saved.size() == 9 ? saved[6] : null;
            fictional = saved.size() == 9 ? saved[7] : saved[6];
            updated = saved.size() == 9 ? saved[8] : saved[7];
            cached = true;
        }
        var previous = Storage.getValue("goal_attempt_v3");
        if (previous instanceof Lang.Number) { attempted = previous; }
    }

    function refresh(force) {
        if (loading) { return; }
        var now = Time.now().value();
        if (!force && attempted > 0 &&
            (now < attempted || now - attempted < REFRESH_SECONDS)) { return; }
        attempted = now;
        Storage.setValue("goal_attempt_v3", attempted); // failures also get the cooldown
        loading = true;
        error = "";
        WatchUi.requestUpdate();
        var options = {
            :method => Communications.HTTP_REQUEST_METHOD_GET,
            :responseType => Communications.HTTP_RESPONSE_CONTENT_TYPE_JSON
        };
        if (force) { options[:headers] = { "X-RunClub-Refresh" => "1" }; }
        Communications.makeWebRequest(GOAL_URL, null, options, method(:onResponse));
    }

    function onResponse(code as Lang.Number,
                        data as Lang.Dictionary or Lang.String or Lang.ByteArray or PersistedContent.Iterator or Null) as Void {
        loading = false;
        if (code != 200 || !(data instanceof Lang.Dictionary)) {
            error = code == 409 ? "Assign watch in RunClub" :
                    code == 401 ? "Check hub token" :
                    code == 503 ? "Configure RunClub hub" : "Bridge offline (" + code.toString() + ")";
            WatchUi.requestUpdate();
            return;
        }
        var name = data["athlete"];
        var total = data["weekly_distance_m"];
        var start = data["week_start"];
        if (!(name instanceof Lang.String) || !(start instanceof Lang.String) ||
            !(total instanceof Lang.Number || total instanceof Lang.Float ||
              total instanceof Lang.Double || total instanceof Lang.Long)) {
            error = "Goal data unavailable";
            WatchUi.requestUpdate();
            return;
        }
        athlete = name;
        color = data["color"] == "orange" ? "orange" : "cyan";
        units = data["units"] == "km" ? "km" : "mi";
        weekStart = start;
        distance = total.toFloat();
        var target = data["goal_distance_m"];
        goal = target instanceof Lang.Number || target instanceof Lang.Float ||
               target instanceof Lang.Double || target instanceof Lang.Long ? target.toFloat() : null;
        var pace = data["pace_goal_s_per_mile"];
        paceGoal = pace instanceof Lang.Number || pace instanceof Lang.Float ||
                   pace instanceof Lang.Double || pace instanceof Lang.Long ? pace.toNumber() : null;
        fictional = data["fictional"] == true;
        updated = Time.now().value();
        cached = true;
        error = "";
        Storage.setValue("weekly_goal", [athlete, color, units, weekStart, distance, goal, paceGoal, fictional, updated]);
        WatchUi.requestUpdate();
    }

    function accent() { return color == "orange" ? ORANGE : CYAN; }
    function stale() {
        if (!cached) { return false; }
        var now = Time.now().value();
        return now < updated || now - updated >= REFRESH_SECONDS;
    }
    function amount(meters) { return (units == "km" ? meters / 1000.0 : meters / 1609.344).format("%.1f"); }
    function progress() {
        if (goal == null || goal <= 0) { return 0; }
        var p = (distance / goal * 100).toNumber();
        return p > 100 ? 100 : p;
    }
    function headline() {
        if (!cached) { return "-- / -- " + units; }
        if (goal == null || goal <= 0) { return amount(distance) + " " + units; }
        return amount(distance) + " / " + amount(goal) + " " + units;
    }
    function goalStatement() {
        if (!cached) { return "-- " + units + " | Any Pace"; }
        if (goal == null || goal <= 0) { return "No weekly goal"; }
        var target = amount(goal) + " " + units + " | ";
        if (paceGoal == null || paceGoal <= 0) { return target + "Any Pace"; }
        var seconds = units == "km" ? (paceGoal / 1.609344).toNumber() : paceGoal;
        var minutes = (seconds / 60).toNumber();
        var remainder = seconds % 60;
        return target + minutes.toString() + ":" + (remainder < 10 ? "0" : "") +
               remainder.toString() + (units == "km" ? " min/km avg" : " min/mi avg");
    }
    function hint() {
        if (error.length() > 0) {
            return error == "Assign watch in RunClub" ? "Watch not assigned" :
                   error == "Check hub token" ? "Hub token invalid" :
                   error == "Configure RunClub hub" ? "Hub setup needed" : "Sync watch";
        }
        return !cached || stale() ? "Sync watch" : "";
    }
    function statement() {
        if (loading) { return "Syncing..."; }
        var message = hint();
        if (message.length() > 0) { return message; }
        if (goal == null || goal <= 0) { return "Goal not set"; }
        return amount(distance) + " " + units + " | " +
               (progress() >= 100 ? "Goal reached" : progress().toString() + "% complete");
    }
}

(:glance)
class RunClubBridgeView extends WatchUi.View {
    var status;
    function initialize() { WatchUi.View.initialize(); status = new GoalStatus(); }
    function onShow() { status.refresh(false); }
    function onUpdate(dc) {
        var w = dc.getWidth(); var h = dc.getHeight(); var x = w / 2;
        dc.setColor(TEXT, BG); dc.clear();
        dc.setColor(YELLOW, BG);
        dc.drawText(x, (h * 14 / 100).toNumber(), Graphics.FONT_SMALL, "RunClub", Graphics.TEXT_JUSTIFY_CENTER);
        dc.setColor(TEXT, BG);
        dc.drawText(x, (h * 29 / 100).toNumber(), Graphics.FONT_XTINY, "Weekly Goal", Graphics.TEXT_JUSTIFY_CENTER);
        var value = status.goalStatement();
        var valueFont = dc.getTextWidthInPixels(value, Graphics.FONT_SMALL) > w * 72 / 100 ?
                        Graphics.FONT_XTINY : Graphics.FONT_SMALL;
        dc.setColor(status.accent(), BG);
        dc.drawText(x, (h * 43 / 100).toNumber(), valueFont, value, Graphics.TEXT_JUSTIFY_CENTER);
        dc.setColor(MUTED, BG);
        dc.drawText(x, (h * 58 / 100).toNumber(), Graphics.FONT_XTINY, status.statement(), Graphics.TEXT_JUSTIFY_CENTER);
        var barX = (w * 20 / 100).toNumber(); var barW = w - barX * 2;
        var barY = (h * 72 / 100).toNumber();
        dc.setColor(BORDER, BG); dc.fillRectangle(barX, barY, barW, 12);
        dc.setColor(status.progress() >= 100 ? GREEN : status.accent(), BG);
        dc.fillRectangle(barX, barY, (barW * status.progress() / 100).toNumber(), 12);
    }
}

class RunClubBridgeDelegate extends WatchUi.BehaviorDelegate {
    var view;
    function initialize(v) { WatchUi.BehaviorDelegate.initialize(); view = v; }
    function onSelect() { view.status.refresh(true); return true; }
}

(:glance)
class RunClubBridgeGlance extends WatchUi.GlanceView {
    var status;
    function initialize() { WatchUi.GlanceView.initialize(); status = new GoalStatus(); }
    function onShow() { status.refresh(false); }
    function onUpdate(dc) {
        var w = dc.getWidth(); var h = dc.getHeight();
        dc.setColor(TEXT, BG); dc.clear();
        dc.setColor(YELLOW, BG);
        dc.drawText(13, 3, Graphics.FONT_XTINY, "RunClub / Weekly Goal", Graphics.TEXT_JUSTIFY_LEFT);
        dc.setColor(TEXT, BG);
        dc.drawText(13, (h * 38 / 100).toNumber(), Graphics.FONT_XTINY, status.headline(), Graphics.TEXT_JUSTIFY_LEFT);
        var barY = h - 12; var barW = w - 28;
        dc.setColor(BORDER, BG); dc.fillRectangle(13, barY, barW, 7);
        dc.setColor(status.progress() >= 100 ? GREEN : status.accent(), BG);
        dc.fillRectangle(13, barY, (barW * status.progress() / 100).toNumber(), 7);
    }
}
