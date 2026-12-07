(() => {

    const i18n = AirCANnect.i18n;
    const REPORT_RETAINED_REASON = "report_source_changed_incomplete";
    const REPORT_LOW_SPACE_REASON = "report_storage_low_space";
    const REPORT_LOW_SPACE_NOTICE = i18n.message("report.low_space");

    function reportFailureMessage(value) {
      if (value && value.key) return value;
      let data = value;
      if (typeof value === "string") {
        try { data = JSON.parse(value); } catch (_) { data = {error: value}; }
      }
      const error = data && data.error || i18n.message("report.unavailable");
      if (data && data.source_preservation_failed) {
        return i18n.message("report.source_preservation_failed", {
          error: i18n.error(error),
        });
      }
      return error === REPORT_LOW_SPACE_REASON ? REPORT_LOW_SPACE_NOTICE : i18n.error(error);
    }

    const REPORT_RETAINED_NOTICE =
      i18n.message("report.retained");

    function fmtMinutes(minutes) {
      const value = Number(minutes);
      if (!Number.isFinite(value) || value <= 0) return "--";
      const hours = Math.floor(value / 60);
      const mins = value - hours * 60;
      if (!hours) return mins + "m";
      return hours + "h" + (mins ? " " + mins + "m" : "");
    }

    function fmtReportDate(ms) {
      const date = new Date(Number(ms));
      if (Number.isNaN(date.getTime())) return "--";
      return date.getFullYear() + "-" +
        AirCANnect.format.pad2(date.getMonth() + 1) + "-" +
        AirCANnect.format.pad2(date.getDate());
    }

    function selectedReportNight() {
      return reportSummary?.nights[0] || null;
    }

    function startOfMonth(ms) {
      const date = new Date(Number(ms));
      return new Date(date.getFullYear(), date.getMonth(), 1);
    }

    function pickReportNight(id) {
      reportSelectedNightId = String(id);
      cancelReportRequests();
      closeReportCalendar();
      resetReportData();
      const preview = reportTrendByDay.get(reportSelectedNightId);
      reportSummary = {nights: [{id: reportSelectedNightId, ...preview}], oximetry: []};
      renderReportSummary();
      updateReportZoomControls();
      loadReportSummary(true);
    }

    function stepReportNight(delta) {
      const next = delta > 0 ? reportSummary?.older : reportSummary?.newer;
      if (next) pickReportNight(next);
    }

    function selectLatestReportNight() {
      if (reportSummary?.latest) pickReportNight(reportSummary.latest);
    }

    function normalizeReportChartPreferences(stored) {
      const known = reportChartDefs.map((definition) => definition.key);
      const knownSet = new Set(known);

      const order = [];
      const seen = new Set();
      if (stored && Array.isArray(stored.order)) {
        stored.order.forEach((key) => {
          if (!knownSet.has(key) || seen.has(key)) return;
          seen.add(key);
          order.push(key);
        });
      }
      known.forEach((key) => {
        if (!seen.has(key)) order.push(key);
      });

      const collapsed = new Set();
      if (stored && Array.isArray(stored.collapsed)) {
        stored.collapsed.forEach((key) => {
          if (knownSet.has(key)) collapsed.add(key);
        });
      }

      const hidden = new Set();
      if (stored && Array.isArray(stored.hidden)) {
        stored.hidden.forEach((key) => {
          if (knownSet.has(key)) hidden.add(key);
        });
      }
      return {order, collapsed, hidden};
    }

    function loadReportMarkerPreferences() {
      try {
        const stored = JSON.parse(localStorage.getItem(
          REPORT_MARKER_PREFERENCES_KEY) || "[]");
        if (Array.isArray(stored)) {
          const known = new Set(reportChartDefs.filter((def) =>
            def.type !== "events").map((def) => def.key));
          return new Set(stored.filter((key) => known.has(key)));
        }
      } catch (error) {
        // Missing or unreadable browser preferences leave markers enabled.
      }
      return new Set();
    }

    function setReportMarkersVisible(key, visible) {
      if (visible) reportMarkersHidden.delete(key);
      else reportMarkersHidden.add(key);
      drawReportItems();

      try {
        localStorage.setItem(REPORT_MARKER_PREFERENCES_KEY,
          JSON.stringify(Array.from(reportMarkersHidden)));
      } catch (error) {
        AirCANnect.ui.message("reportMsg",
          i18n.message("report.marker_save_failed"), false);
      }
    }

    function loadLegacyReportChartPreferences() {
      try {
        const stored = JSON.parse(localStorage.getItem(
          REPORT_CHART_PREFERENCES_KEY) || "null");
        return stored && typeof stored === "object" ? stored : null;
      } catch (error) {
        return null;
      }
    }

    function clearLegacyReportChartPreferences() {
      try {
        localStorage.removeItem(REPORT_CHART_PREFERENCES_KEY);
      } catch (error) {
        // Browser storage may be disabled.
      }
    }

    function reportPreferencesPayload() {
      return {
        version: 1,
        base_revision: reportPreferencesRevision,
        order: reportChartPreferences.order.slice(),
        hidden: Array.from(reportChartPreferences.hidden || []),
        collapsed: Array.from(reportChartPreferences.collapsed || []),
      };
    }

    function applyReportPreferencesSnapshot(data, preserveDraft = false) {
      if (!data || (data.state !== "ready" && data.state !== "saving")) {
        return;
      }

      reportPreferencesRevision = Number(data.revision || 0);
      if (!preserveDraft) {
        reportChartPreferences = normalizeReportChartPreferences(data);
        if (AirCANnect.pages.isActive("report")) {
          renderReportCharts();
          signalStoreExpandedChartKeys().forEach((key) =>
            ensureSignalStoreChartLoaded(key));
        }
      }
      if (data.stored) clearLegacyReportChartPreferences();
    }

    async function persistReportChartPreferences() {
      reportPreferencesSaveQueued = true;
      if (reportPreferencesSavePromise) return reportPreferencesSavePromise;

      reportPreferencesSavePromise = (async () => {
        while (reportPreferencesSaveQueued) {
          reportPreferencesSaveQueued = false;
          const payload = reportPreferencesPayload();
          const afterSerial =
            AirCANnect.snapshots.read("report_preferences").serial;
          const response = await AirCANnect.http.requestOk(
            "/api/report/preferences", {
              method: "POST",
              headers: {"Content-Type": "application/json"},
              body: JSON.stringify(payload),
            });
          const accepted = await response.json();
          const requestId = Number(accepted.request || 0);
          const result = await AirCANnect.snapshots.wait(
            "report_preferences",
            (data) => Number(data.update || 0) === requestId,
            afterSerial, 8000, i18n.message("report.preferences_timeout"));

          if (!result.update_ok) {
            if (result.update_error === "revision_conflict") {
              applyReportPreferencesSnapshot(result, true);
              reportPreferencesSaveQueued = true;
              continue;
            }
            applyReportPreferencesSnapshot(result);
            throw i18n.failure(result.update_error ||
              i18n.message("report.preferences_failed"));
          }
          applyReportPreferencesSnapshot(result, reportPreferencesSaveQueued);
        }
      })().catch((error) => {
        const current = AirCANnect.snapshots.read("report_preferences").data;
        applyReportPreferencesSnapshot(current);
        AirCANnect.ui.message("reportMsg", i18n.error(error), false);
      }).finally(() => {
        reportPreferencesSavePromise = null;
        if (reportPreferencesSaveQueued) persistReportChartPreferences();
      });
      return reportPreferencesSavePromise;
    }

    async function ensureReportChartPreferences() {
      if (reportPreferencesLoaded) return;
      if (reportPreferencesLoadPromise) return reportPreferencesLoadPromise;

      reportPreferencesLoadPromise = (async () => {
        try {
          const response = await AirCANnect.http.requestOk(
            "/api/report/preferences", {cache: "no-store"});
          let data = await response.json();
          AirCANnect.snapshots.publish("report_preferences", data);
          if (data.state === "loading") {
            const afterSerial =
              AirCANnect.snapshots.read("report_preferences").serial;
            data = await AirCANnect.snapshots.wait(
              "report_preferences", (next) => next.state === "ready",
              afterSerial, 5000, i18n.message("report.preferences_load_timeout"));
          }

          const preserveDraft = !!reportPreferencesSavePromise;
          applyReportPreferencesSnapshot(data, preserveDraft);
          if (!data.stored && legacyReportChartPreferences &&
              !preserveDraft) {
            reportChartPreferences = normalizeReportChartPreferences(
              legacyReportChartPreferences);
            persistReportChartPreferences();
          }
        } catch (error) {
          if (legacyReportChartPreferences) {
            reportChartPreferences = normalizeReportChartPreferences(
              legacyReportChartPreferences);
          }
        }
        reportPreferencesLoaded = true;
      })().finally(() => {
        reportPreferencesLoadPromise = null;
      });
      return reportPreferencesLoadPromise;
    }

    function saveReportChartPreferences() {
      persistReportChartPreferences();
    }

    function reportChartIsHidden(key) {
      return reportChartPreferences.hidden instanceof Set &&
        reportChartPreferences.hidden.has(key);
    }

    function visibleReportChartOrder() {
      const definitions = new Map(reportChartDefs.map((definition) =>
        [definition.key, definition]));
      return reportChartPreferences.order.filter((key) => {
        if (reportChartIsHidden(key)) return false;
        const definition = definitions.get(key);
        if (!definition) return false;
        if (onlyOximetryPlots() && !oximetryChannels.includes(key)) return false;
        if (onlyOximetryPlots() || (oximetryView.source && oximetryChannels.includes(key)))
          return reportSignalTracks(key).length > 0;
        if (definition.type === "events") {
          return !!((reportResult && reportResult.events_available) ||
            reportBaseEvents.length);
        }
        if (!definition.optional) return true;

        const series = definition.series || [definition];
        return series.some((item) =>
          (reportSeries[item.key] || []).length > 0 ||
          (reportBaseSeries[item.key] || []).length > 0 ||
          reportSignalTracks(item.key).length > 0);
      });
    }

    function moveReportChart(key, delta) {
      const visible = visibleReportChartOrder();
      const visibleIndex = visible.indexOf(key);
      const targetIndex = visibleIndex + delta;
      if (visibleIndex < 0 || targetIndex < 0 ||
          targetIndex >= visible.length) return;

      const order = reportChartPreferences.order;
      const index = order.indexOf(key);
      const target = order.indexOf(visible[targetIndex]);
      [order[index], order[target]] = [order[target], order[index]];
      saveReportChartPreferences();
      renderReportCharts();
      renderReportChartOptions();
    }

    function toggleReportChartCollapsed(key) {
      if (reportChartPreferences.collapsed.has(key)) {
        reportChartPreferences.collapsed.delete(key);
        ensureSignalStoreChartLoaded(key);
      } else {
        reportChartPreferences.collapsed.add(key);
      }
      saveReportChartPreferences();
      renderReportCharts();
    }

    function setReportChartVisible(key, visible) {
      if (!(reportChartPreferences.hidden instanceof Set)) {
        reportChartPreferences.hidden = new Set();
      }
      if (visible) {
        reportChartPreferences.hidden.delete(key);
        ensureSignalStoreChartLoaded(key);
      } else {
        reportChartPreferences.hidden.add(key);
      }
      saveReportChartPreferences();
      renderReportCharts();
      renderReportChartOptions();
    }

    function moveReportChartOption(key, delta) {
      const order = reportChartPreferences.order;
      const index = order.indexOf(key);
      const target = index + delta;
      if (index < 0 || target < 0 || target >= order.length) return;

      [order[index], order[target]] = [order[target], order[index]];
      saveReportChartPreferences();
      renderReportCharts();
      renderReportChartOptions();
    }

    function renderReportChartOptions() {
      const host = document.getElementById("reportChartOptions");
      if (!host) return;

      i18n.text(host, "");
      const definitions = new Map(reportChartDefs.map((definition) =>
        [definition.key, definition]));
      reportChartPreferences.order.forEach((key, index) => {
        const definition = definitions.get(key);
        if (!definition) return;

        const row = document.createElement("div");
        row.className = "report-chart-option";
        const label = document.createElement("label");
        const checkbox = document.createElement("input");
        checkbox.type = "checkbox";
        checkbox.checked = !reportChartIsHidden(key);
        checkbox.onchange = () => setReportChartVisible(
          key, checkbox.checked);
        const caption = document.createElement("span");
        i18n.text(caption, definition.title);
        label.append(checkbox, caption);
        row.appendChild(label);

        [-1, 1].forEach((delta) => {
          const button = document.createElement("button");
          button.className = "btn";
          button.type = "button";
          i18n.text(button, delta < 0 ? "\u2191" : "\u2193");
          i18n.text(button, delta < 0 ? i18n.message("report.move_up") : i18n.message("report.move_down"), "title");
          button.disabled = delta < 0 ? index === 0 :
            index === reportChartPreferences.order.length - 1;
          button.onclick = () => moveReportChartOption(key, delta);
          row.appendChild(button);
        });
        host.appendChild(row);
      });
    }

    function showReportChartOptions() {
      const dialog = document.getElementById("reportChartsDialog");
      if (!dialog) return;
      renderReportChartOptions();
      dialog.showModal();
    }

    function resetReportChartPreferences() {
      reportChartPreferences = normalizeReportChartPreferences(null);
      saveReportChartPreferences();
      renderReportChartOptions();
      renderReportCharts();
    }

    function appendReportChartActions(title, key) {
      const actions = document.createElement("span");
      actions.className = "report-chart-actions";
      const visible = visibleReportChartOrder();
      const index = visible.indexOf(key);

      if (key !== "events") {
        const label = document.createElement("label");
        label.className = "report-chart-markers";
        i18n.text(label, i18n.message("report.markers_hint"), "title");
        const markers = document.createElement("input");
        markers.type = "checkbox";
        markers.checked = !reportMarkersHidden.has(key);
        i18n.text(markers, i18n.message("report.markers_for", {
          channel: reportChartDefinition(key).title,
        }), "aria-label");
        markers.onchange = () => setReportMarkersVisible(key, markers.checked);
        const caption = document.createElement("span");
        i18n.text(caption, i18n.message("report.markers"));
        label.append(markers, caption);
        actions.appendChild(label);
      }

      const up = document.createElement("button");
      up.className = "btn report-chart-action";
      up.type = "button";
      i18n.text(up, i18n.message("report.move_up"), "title");
      i18n.text(up, "\u2191");
      up.disabled = index <= 0;
      up.onclick = () => moveReportChart(key, -1);
      actions.appendChild(up);

      const down = document.createElement("button");
      down.className = "btn report-chart-action";
      down.type = "button";
      i18n.text(down, i18n.message("report.move_down"), "title");
      i18n.text(down, "\u2193");
      down.disabled = index < 0 ||
        index >= visible.length - 1;
      down.onclick = () => moveReportChart(key, 1);
      actions.appendChild(down);

      const collapsed = reportChartPreferences.collapsed.has(key);
      const toggle = document.createElement("button");
      toggle.className = "btn report-chart-action";
      toggle.type = "button";
      i18n.text(toggle, collapsed ? i18n.message("report.expand") : i18n.message("report.collapse"), "title");
      i18n.text(toggle, collapsed ? "\u25b8" : "\u25be");
      toggle.onclick = () => toggleReportChartCollapsed(key);
      actions.appendChild(toggle);

      title.appendChild(actions);
    }

    function toggleReportCalendar() {
      const pop = document.getElementById("reportCalPop");
      if (!pop) return;
      if (pop.classList.contains("open")) {
        closeReportCalendar();
        return;
      }
      const selected = selectedReportNight();
      reportCalView = selected ? new Date(+selected.id.slice(0, 4), +selected.id.slice(4, 6) - 1, 1)
        : startOfMonth(Date.now());
      loadReportCalendar();
      renderReportCalendar();
      positionReportCalendar();
      pop.classList.add("open");
    }

    function positionReportCalendar() {
      const pop = document.getElementById("reportCalPop");
      const button = document.getElementById("reportDateBtn");
      if (!pop || !button) return;
      const rect = button.getBoundingClientRect();
      const maxLeft = window.innerWidth - 262 - 8;
      let left = rect.left;
      if (left > maxLeft) left = maxLeft;
      if (left < 8) left = 8;
      pop.style.left = left + "px";
      pop.style.top = (rect.bottom + 6) + "px";
    }

    function closeReportCalendar() {
      const pop = document.getElementById("reportCalPop");
      if (pop) pop.classList.remove("open");
    }

    function stepReportCalMonth(delta) {
      if (!reportCalView) reportCalView = startOfMonth(Date.now());
      reportCalView = new Date(reportCalView.getFullYear(),
                              reportCalView.getMonth() + delta, 1);
      loadReportCalendar();
      renderReportCalendar();
    }

    async function loadReportCalendar() {
      const request = ++reportCalendarRequest;
      const month = reportCalendarMonth();
      const show = body => {
        if (request !== reportCalendarRequest || !body?.calendar) return;
        reportCalendarPage = {month, rows: body.calendar};
        renderReportCalendar();
      };

      try {
        const {body} = await fetchReportPage("?month=" + month + "01", saved => {
          if (reportCalendarPage?.month !== month) show(saved);
        });
        show(body);
      } catch (error) {
        if (request === reportCalendarRequest) AirCANnect.ui.message("reportMsg", i18n.error(error), false, true);
      }
    }

    function reportCalendarMonth() {
      return String(reportCalView.getFullYear()) + AirCANnect.format.pad2(reportCalView.getMonth() + 1);
    }

    function renderReportCalendar() {
      const label = document.getElementById("reportCalMonth");
      const grid = document.getElementById("reportCalGrid");
      if (!label || !grid || !reportCalView) return;
      const year = reportCalView.getFullYear();
      const month = reportCalView.getMonth();
      const prefix = reportCalendarMonth();
      const rows = reportCalendarPage?.month === prefix ? reportCalendarPage.rows :
        [...reportTrendByDay.values(), ...(reportSummary?.nights || [])];
      const byDay = {};
      for (const night of rows) {
        if (!night.id.startsWith(prefix)) continue;
        const day = Number(night.id.slice(-2));
        byDay[day] = {
          id: night.id,
          duration: night.duration_min,
          cpap: night.has_sessions ?? (night.sessions ? night.sessions.length > 0 : night.duration_min > 0),
          oxi: night.has_oximetry ?? Boolean(night.oximetryOnly ||
            reportSummary?.oximetry?.some(file => file.day === night.id)),
        };
      }
      const selected = selectedReportNight();
      const selId = selected ? String(selected.id) : "";

      const key = JSON.stringify([prefix, i18n.language(), selId,
        byDay]);
      if (key === reportCalendarRenderKey) return;
      reportCalendarRenderKey = key;

      i18n.text(label, new Intl.DateTimeFormat(i18n.language(), {
        month: "long", year: "numeric",
      }).format(reportCalView));
      i18n.text(grid, "");
      const weekday = new Intl.DateTimeFormat(i18n.language(), {weekday: "short"});
      for (let day = 0; day < 7; day++) {
        const cell = document.createElement("div");
        cell.className = "np-dow";
        i18n.text(cell, weekday.format(new Date(2023, 0, 1 + day)));
        grid.appendChild(cell);
      }
      const lead = new Date(year, month, 1).getDay();
      for (let blank = 0; blank < lead; blank++) {
        const cell = document.createElement("div");
        cell.className = "np-day empty";
        grid.appendChild(cell);
      }
      const days = new Date(year, month + 1, 0).getDate();
      for (let day = 1; day <= days; day++) {
        const cell = document.createElement("div");
        i18n.text(cell, String(day));
        const night = byDay[day];
        if (night) {
          cell.className = "np-day has" +
            (String(night.id) === selId ? " sel" : "");
          cell.classList.toggle("cpap", night.cpap);
          cell.classList.toggle("oximetry", night.oxi);
          const details = [];
          if (night.cpap) details.push("CPAP");
          if (night.oxi) details.push(i18n.message("ui.oximetry"));
          if (night.duration > 0) details.push(fmtMinutes(night.duration));
          i18n.text(cell, i18n.join(details, " · "), "title");
          cell.onclick = () => pickReportNight(night.id);
        } else {
          cell.className = "np-day";
        }
        grid.appendChild(cell);
      }
    }

    document.addEventListener("click", (event) => {
      const pop = document.getElementById("reportCalPop");
      if (!pop || !pop.classList.contains("open")) return;
      if (!event.target.closest || !event.target.closest(".night-picker")) {
        closeReportCalendar();
      }
    });

    // The calendar is position:fixed anchored to the date button; a scroll or
    // resize would leave it detached, so close it on either (capture catches the
    // scroll-container's scroll, which does not bubble).
    function closeReportCalendarOnViewportChange() {
      const pop = document.getElementById("reportCalPop");
      if (pop && pop.classList.contains("open")) closeReportCalendar();
    }
    window.addEventListener("scroll", closeReportCalendarOnViewportChange, true);
    window.addEventListener("resize", closeReportCalendarOnViewportChange);

    function reportNightLoadKey(night) {
      return night && night.id ? String(night.id) : "";
    }

    function fmtReportTime(ms) {
      const date = new Date(Number(ms));
      if (Number.isNaN(date.getTime())) return "--";
      return AirCANnect.format.pad2(date.getHours()) + ":" + AirCANnect.format.pad2(date.getMinutes());
    }

    function reportSessionPreferences(id) {
      let scope = "night", hidden = new Set(), oxi = new Set(), hiddenOxi = new Set();
      try {
        if (id && localStorage.getItem(REPORT_SCOPE_KEY + id) === "sessions") scope = "sessions";
        const saved = id && JSON.parse(localStorage.getItem(REPORT_HIDDEN_KEY + id));
        if (Array.isArray(saved)) hidden = new Set(saved);
        else if (saved) {
          if (Array.isArray(saved.hidden)) hidden = new Set(saved.hidden);
          if (Array.isArray(saved.oxi)) oxi = new Set(saved.oxi);
          if (Array.isArray(saved.hiddenOxi)) hiddenOxi = new Set(saved.hiddenOxi);
        }
      } catch (_) { /* Browser storage is optional. */ }
      return {scope, hidden, oxi, hiddenOxi};
    }

    function effectiveHiddenSessions(sessions, saved, allowOxiOnly) {
      const hidden = new Set(sessions.map(s => Number(s.start)).filter(start => saved.has(start)));
      if (!allowOxiOnly && sessions.every(s => hidden.has(Number(s.start)))) hidden.clear();
      return hidden;
    }

    function applyReportSessionPreferences(nightId, night) {
      const key = nightId ? REPORT_HIDDEN_KEY + nightId : "";
      if (key !== reportSessionPreferenceKey) {
        reportSessionPreferenceKey = key;
        ({scope: reportSavedScope, hidden: reportSavedHiddenStarts, oxi: reportSelectedOxi,
          hiddenOxi: reportHiddenOxi} = reportSessionPreferences(nightId));
      }
      reportSummaryScope = canSelectReportSessions(night) ? reportSavedScope : "night";
      reportHiddenSessions = effectiveHiddenSessions(night?.sessions || [], reportSavedHiddenStarts,
        selectedOxiRecordings().length > 0);
    }

    function saveReportSessionVisibility() {
      try {
        if (reportSavedHiddenStarts.size || reportSelectedOxi.size || reportHiddenOxi.size) {
          const hidden = [...reportSavedHiddenStarts];
          const saved = reportSelectedOxi.size || reportHiddenOxi.size
            ? {hidden, oxi: [...reportSelectedOxi], hiddenOxi: [...reportHiddenOxi]} : hidden;
          localStorage.setItem(reportSessionPreferenceKey, JSON.stringify(saved));
        } else {
          localStorage.removeItem(reportSessionPreferenceKey);
        }
      } catch (_) {
        AirCANnect.ui.message("reportMsg", i18n.message("report.preferences_failed"), false);
      }
    }

    function renderReportSessions(sessions) {
      const container = document.getElementById("reportSessions");
      if (!container) return;
      i18n.text(container, "");
      const recordings = oximetryView.selectors || [];
      const selectedOxi = new Set(selectedOxiRecordings().map(r => r.key));
      const choices = sessions.map(session => {
        const start = Number(session.start);
        const minutes = Number(session.duration_min || 0);
        const end = session.end > start ? Number(session.end) : start + minutes * 60000;
        return {start, end, minutes, selected: !reportHiddenSessions.has(start)};
      });
      for (const recording of recordings) {
        choices.push({...recording, selected: selectedOxi.has(recording.key)});
      }

      const toggleable = choices.length > 1;
      for (const choice of choices) {
        const item = document.createElement(toggleable ? "button" : "span");
        item.className = "report-session " + (choice.key ? "oximetry" : "cpap");
        const source = choice.key ? i18n.message("ui.oximetry") : "CPAP";
        const caption = fmtReportTime(choice.start) + "-" +
          fmtReportTime(choice.end) + " " + (choice.key
            ? AirCANnect.format.duration((choice.end - choice.start) / 1000)
            : fmtMinutes(choice.minutes));
        i18n.text(item, caption);
        i18n.text(item, source, "title");
        i18n.text(item, i18n.join([source, caption], " · "), "aria-label");

        if (toggleable) {
          item.type = "button";
          item.setAttribute("aria-pressed", String(choice.selected));
          item.classList.add("toggle");
          item.classList.toggle("hidden", !choice.selected);
          item.onclick = () => {
            if (choice.selected && choices.filter(c => c.selected).length === 1) return;
            reportSavedHiddenStarts = new Set(reportHiddenSessions);
            if (choice.key && reportSummaryScope === "night") {
              if (choice.selected) reportHiddenOxi.add(choice.key);
              else reportHiddenOxi.delete(choice.key);
            } else if (choice.key) {
              // Materialize the default selection on an oximetry-only night.
              for (const key of selectedOxi) reportSelectedOxi.add(key);
              if (choice.selected) reportSelectedOxi.delete(choice.key);
              else reportSelectedOxi.add(choice.key);
            } else {
              if (choice.selected) reportSavedHiddenStarts.add(choice.start);
              else reportSavedHiddenStarts.delete(choice.start);
            }

            saveReportSessionVisibility();
            if (!choice.key) {
              cancelReportPeriodRequest();
              reportSelectionResult = null;
            }
            if (choice.key || selectedOxi.size) resetReportZoom();
            renderReportSummary();
            renderReportCharts();
            if (!choice.key && reportSummaryScope === "sessions") loadReportPeriod(true);
          };
        }
        container.appendChild(item);
      }
    }

    function renderReportEventCounts(result) {
      const container = document.getElementById("reportEventCounts");
      if (!container) return;
      i18n.text(container, "");
      // Event source not covered for this night: counts are unknown, not zero.
      const unavailable = !result || result.events_available === false ||
        !!(result.missing_event_mask & 1);
      reportEventCountFields.forEach((item) => {
        const count = result ? Number(result[item.field] || 0) : 0;
        const chip = document.createElement("span");
        chip.className = "evt";
        const def = reportEventDefs.find((entry) => entry.key === item.key);
        const dot = document.createElement("span");
        dot.className = "report-legend-dot";
        dot.style.background = def.color;
        chip.appendChild(dot);
        chip.appendChild(document.createTextNode(item.key));
        const value = document.createElement("b");
        i18n.text(value, unavailable ? "--" : String(count));
        chip.appendChild(value);
        container.appendChild(chip);
      });
      if (unavailable && result) {
        const note = document.createElement("span");
        note.className = "report-res-badge";
        i18n.text(note, i18n.message("report.events_not_captured"));
        container.appendChild(note);
      }
    }

    function resetReportData() {
      abortReportBlockRequests();
      clearOximetryView();
      cancelReportPeriodRequest();
      reportSelectionResult = null;
      reportFinishDrag(true, false);
      cancelReportRangeRequest();
      disconnectReportResizeObserver();
      reportHiddenSessions.clear();
      reportZoom = null;
      reportHoverTime = null;
      reportDrag = null;
      reportResult = null;
      reportSeries = {};
      reportEvents = [];
      reportBaseSeries = {};
      reportBaseEvents = [];
      reportSignalStore = null;
      reportBaseLoadedCharts.clear();
      reportBaseChartPromises.clear();
      reportBaseChartFailures.clear();
      reportCurrentNightId = "";
      reportCurrentRevision = "";
      reportCurrentGeneration = 0;
      reportRangeView = null;
      reportRangeToken++;
      reportDrawItems = [];
      setReportPin(null);
      reportDrawPending = false;
      reportDrawRetryCount = 0;
      const charts = document.getElementById("reportCharts");
      if (charts) i18n.text(charts, "");
    }

    function lruGet(cache, key) {
      if (!cache.has(key)) return null;
      const value = cache.get(key);
      cache.delete(key);
      cache.set(key, value);
      return value;
    }

    function lruSet(cache, key, value, maxEntries) {
      if (cache.has(key)) cache.delete(key);
      cache.set(key, value);
      while (cache.size > maxEntries) {
        const oldest = cache.keys().next().value;
        cache.delete(oldest);
      }
    }

    function openReportCache() {
      if (reportCacheOpening) return reportCacheOpening;
      reportCacheOpening = new Promise((resolve) => {
        let settled = false;
        const finish = (db) => { settled = true; resolve(db); };
        try {
          const request = window.indexedDB.open("aircannect-reports-v1", 2);
          request.onupgradeneeded = (event) => {
            const db = request.result;
            const pages = db.createObjectStore("pages", {keyPath: "key"});
            pages.createIndex("saved", "saved");

            if (!event.oldVersion) {
              db.createObjectStore("entries", {keyPath: "key"}).createIndex("saved", "saved");
              db.createObjectStore("size");
              return;
            }

            const entries = request.transaction.objectStore("entries");
            const sizes = request.transaction.objectStore("size");
            const readTotal = sizes.get("total");
            readTotal.onsuccess = () => {
              const total = readTotal.result || {bytes: 0, count: 0};
              const moved = {bytes: 0, count: 0};
              const remove = (row) => {
                total.bytes -= row.bytes;
                total.count--;
                entries.delete(row.key);
              };

              const legacy = entries.get("summary");
              legacy.onsuccess = () => { if (legacy.result) remove(legacy.result); };

              const cursor = entries.openCursor(IDBKeyRange.bound("page:", "page;", false, true));
              cursor.onsuccess = () => {
                const item = cursor.result;
                if (item) {
                  const row = item.value;
                  pages.put(row);
                  moved.bytes += row.bytes;
                  moved.count++;
                  remove(row);
                  item.continue();
                } else {
                  sizes.put(total, "total");
                  sizes.put(moved, "pages");
                }
              };
            };
          };
          request.onerror = request.onblocked = () => finish(null);
          request.onsuccess = () => {
            const db = request.result;
            if (settled) { db.close(); return; }
            db.onversionchange = () => { db.close(); reportCacheOpening = null; };
            db.onclose = () => { reportCacheOpening = null; };
            finish(db);
          };
        } catch (_) { finish(null); }
      });
      return reportCacheOpening;
    }

    async function readReportCache(keys, table = "entries") {
      const values = new Map();
      if (!keys.length) return values;
      const db = await openReportCache();
      if (!db) return values;

      return new Promise((resolve) => {
        try {
          const tx = db.transaction(table, "readonly");
          const store = tx.objectStore(table);
          keys.forEach((key) => {
            const request = store.get(key);
            request.onsuccess = () => {
              if (request.result) values.set(key, request.result.value);
            };
          });
          tx.oncomplete = () => resolve(values);
          tx.onerror = tx.onabort = () => resolve(new Map());
        } catch (_) { resolve(new Map()); }
      });
    }

    async function writeReportCache(entries, table = "entries") {
      if (!entries.length) return;
      const db = await openReportCache();
      if (!db) return;

      // IndexedDB serializes writers, including writers in other tabs. Evict in
      // the same transaction so neither byte accounting nor the cap can race.
      return new Promise((resolve) => {
        try {
          const pages = table === "pages";
          const maxBytes = pages ? REPORT_PAGE_CACHE_MAX_BYTES : REPORT_CACHE_MAX_BYTES;
          const maxEntries = pages ? REPORT_PAGE_CACHE_MAX_ENTRIES : REPORT_CACHE_MAX_ENTRIES;
          const totalKey = pages ? "pages" : "total";
          const tx = db.transaction([table, "size"], "readwrite");
          const store = tx.objectStore(table);
          const sizeStore = tx.objectStore("size");
          const sizeRequest = sizeStore.get(totalKey);
          sizeRequest.onsuccess = () => {
            const total = sizeRequest.result || {bytes: 0, count: 0};
            let remaining = entries.length;
            const finish = () => {
              if (--remaining) return;
              const cursor = store.index("saved").openCursor();
              cursor.onsuccess = () => {
                const row = cursor.result;
                if (row && (total.bytes > maxBytes || total.count > maxEntries)) {
                  total.bytes -= row.value.bytes;
                  total.count--;
                  row.delete();
                  row.continue();
                } else {
                  sizeStore.put(total, totalKey);
                }
              };
            };
            entries.forEach(({key, value, bytes}) => {
              const previous = store.get(key);
              previous.onsuccess = () => {
                const old = previous.result;
                const cost = bytes + key.length * 2 + 256;
                total.bytes += cost - (old ? old.bytes : 0);
                if (!old) total.count++;
                store.put({key, value, bytes: cost, saved: Date.now()});
                finish();
              };
            });
          };
          tx.oncomplete = tx.onerror = tx.onabort = () => resolve();
        } catch (_) { resolve(); }
      });
    }

    function signalStorePersistentKey(key, context) {
      return "block:" + context.revision + ":" + key;
    }

    function activateSignalStoreNight(nightId, revision, generation, store) {
      abortReportBlockRequests();
      cancelReportRangeRequest();

      const nightPrefix = String(nightId) + ":";
      const generationPrefix = nightPrefix + generation + ":";
      reportSignalBlockCache.forEach((entry, key) => {
        if (key.startsWith(nightPrefix) &&
            (!key.startsWith(generationPrefix) ||
             (!entry.closed && entry.revision !== String(revision)))) {
          reportSignalBlockCache.delete(key);
        }
      });

      reportSeries = {};
      reportEvents = [];
      reportBaseSeries = {};
      reportBaseEvents = [];
      reportSignalStore = store || null;
      reportBaseLoadedCharts.clear();
      reportBaseChartPromises.clear();
      reportBaseChartFailures.clear();
      reportCurrentNightId = String(nightId || "");
      reportCurrentRevision = String(revision || "");
      reportCurrentGeneration = Number(generation) || 0;
      reportRangeView = null;
      reportRangeToken++;
    }

    function reportRange() {
      return reportTimeBounds(selectedSignalRanges());
    }

    function reportTimeBounds(sessions, recordings) {
      let start = Infinity;
      let end = -Infinity;
      for (const s of sessions) {
        start = Math.min(start, s.start);
        end = Math.max(end, s.end);
      }
      for (const r of recordings || []) {
        start = Math.min(start, r.from);
        end = Math.max(end, r.to);
      }
      if (!Number.isFinite(start) || !Number.isFinite(end) || end <= start) {
        start = Number(reportResult && reportResult.start || 0);
        end = Number(reportResult && reportResult.end || 0);
      }
      return {start, end};
    }

    function reportSessionRanges() {
      const sessions = reportResult && Array.isArray(reportResult.sessions) ?
        reportResult.sessions : [];
      return sessions.map((session) => {
        const start = Number(session.start || 0);
        const minutes = Number(session.duration_min || 0);
        const explicitEnd = Number(session.end || 0);
        return {
          start,
          end: explicitEnd > start ? explicitEnd : start + minutes * 60000,
        };
      }).filter((range) => range.start > 0 && range.end > range.start)
        .sort((a, b) => a.start - b.start);
    }

    // An Oxi-only selection has no visible therapy ranges.
    function reportVisibleSessionRanges() {
      const all = reportSessionRanges();
      if (!reportHiddenSessions.size) return all;
      return all.filter(range => !reportHiddenSessions.has(range.start));
    }

    function reportPointRangeIndex(t, ranges) {
      if (!Array.isArray(ranges) || !ranges.length) return 0;
      for (let i = 0; i < ranges.length; i++) {
        if (t >= ranges[i].start && t <= ranges[i].end) return i;
      }
      return -1;
    }

    function reportPointMin(point) {
      if (!point || point.gap) return NaN;
      if (Number.isFinite(point.min)) return point.min;
      return Number.isFinite(point.value) ? point.value : NaN;
    }

    function reportPointMax(point) {
      if (!point || point.gap) return NaN;
      if (Number.isFinite(point.max)) return point.max;
      return Number.isFinite(point.value) ? point.value : NaN;
    }

    function reportPointValue(point) {
      if (!point || point.gap) return NaN;
      if (Number.isFinite(point.value)) return point.value;
      const min = reportPointMin(point);
      const max = reportPointMax(point);
      return Number.isFinite(min) && Number.isFinite(max)
        ? (min + max) / 2
        : NaN;
    }

    function reportPointOverlapsRange(point, range) {
      if (!point || point.gap || !range || !Number.isFinite(point.t)) {
        return false;
      }
      const pointEnd = Number.isFinite(point.end) ? point.end : point.t;
      return pointEnd >= range.start && point.t <= range.end;
    }

    function reportPointOverlapsAnyRange(point, ranges) {
      if (!Array.isArray(ranges) || !ranges.length) return false;
      return ranges.some((range) => reportPointOverlapsRange(point, range));
    }

    function reportSeriesExtent(seriesList) {
      let min = Infinity;
      let max = -Infinity;
      seriesList.forEach((series) => {
        series.forEach((point) => {
          const pointMin = reportPointMin(point);
          const pointMax = reportPointMax(point);
          if (!Number.isFinite(pointMin) || !Number.isFinite(pointMax)) return;
          min = Math.min(min, pointMin);
          max = Math.max(max, pointMax);
        });
      });
      if (!Number.isFinite(min) || !Number.isFinite(max)) {
        return {min: 0, max: 1};
      }
      if (min === max) {
        min -= 1;
        max += 1;
      }
      const pad = Math.max(0.5, (max - min) * 0.08);
      return {min: min - pad, max: max + pad};
    }

    function disconnectReportResizeObserver() {
      if (!reportResizeObserver) return;
      reportResizeObserver.disconnect();
      reportResizeObserver = null;
    }

    function observeReportCanvas(canvas) {
      if (!canvas || typeof ResizeObserver !== "function") return;
      if (!reportResizeObserver) {
        reportResizeObserver = new ResizeObserver(() => {
          scheduleReportDraw();
        });
      }
      reportResizeObserver.observe(canvas);
    }

    function reportVisibleWidthFallback(canvas) {
      let node = canvas ? canvas.parentElement : null;
      while (node) {
        const rect = node.getBoundingClientRect();
        if (rect.width > 24) return rect.width - 24;
        if (node.id === "p-report") break;
        node = node.parentElement;
      }
      const host = document.getElementById("reportCharts");
      return host ? host.clientWidth - 24 : 0;
    }

    function reportSvgBox(svg, fallbackHeight) {
      const rect = svg.getBoundingClientRect();
      const parentRect = svg.parentElement
        ? svg.parentElement.getBoundingClientRect()
        : {width: 0};
      const cssHeight = parseFloat(getComputedStyle(svg).height);
      let measuredWidth = rect.width || svg.clientWidth ||
        Math.max(0, parentRect.width - 24) ||
        reportVisibleWidthFallback(svg);
      // Firefox often has no laid-out width on the first paint after the tab is
      // revealed and never re-fires ResizeObserver for display:none -> shown, so
      // the chart could stay blank until a manual resize. The SVG uses viewBox +
      // preserveAspectRatio="none", so a logical fallback width is stretched to
      // the real CSS width and renders correctly; a later resize/redraw refines
      // the coordinate resolution. Only force a width while the tab is visible.
      if (measuredWidth <= 0 && AirCANnect.pages.isActive("report")) {
        measuredWidth = 800;
      }
      if (measuredWidth <= 0) return null;
      const width = Math.max(320, Math.floor(measuredWidth || 0));
      const height = Math.max(80,
        Math.floor(rect.height || svg.clientHeight || cssHeight ||
          fallbackHeight));
      svg.setAttribute("viewBox", "0 0 " + width + " " + height);
      svg.setAttribute("preserveAspectRatio", "none");
      return {width, height};
    }

    function svgNode(name, attrs) {
      const node = document.createElementNS(SVG_NS, name);
      Object.keys(attrs || {}).forEach((key) => {
        if (key === "aria-label") i18n.text(node, attrs[key], key);
        else node.setAttribute(key, attrs[key]);
      });
      return node;
    }

    function svgText(text, x, y, attrs) {
      const node = svgNode("text", Object.assign({
        x: x.toFixed(1),
        y: y.toFixed(1),
        fill: "#69717f",
        "font-size": "10",
        "font-family": "SF Mono, Consolas, monospace",
      }, attrs || {}));
      i18n.text(node, text);
      return node;
    }

    function clearReportSvg(svg, width, height) {
      i18n.text(svg, "");
      svg._selectionRect = null;
      svg._cursor = null;
      svg._timeTooltip = null;
      svg.appendChild(svgNode("rect", {
        x: "0",
        y: "0",
        width: String(width),
        height: String(height),
        fill: "#080a0f",
      }));
    }

    function reportTimeTicks(start, end, graphW) {
      const steps = [100, 200, 500, 1000, 2000, 5000, 10000, 15000, 30000,
        60000, 120000, 300000, 600000, 900000, 1800000,
        3600000, 7200000, 10800000, 21600000, 43200000, 86400000];
      const step = steps.find((value) => {
        const chars = value < 1000 ? 12 : value < 60000 ? 8 : 5;
        return value * graphW >= (end - start) * (chars * REPORT_TICK_CHAR_PX + 6);
      }) || 86400000;
      const offset = -new Date(start).getTimezoneOffset() * 60000;
      const first = Math.ceil((start + offset) / step) * step - offset;
      const ticks = [];

      for (let time = first; time <= end; time += step) {
        const label = step < 1000
          ? fmtReportClock(time) + "." + String(new Date(time).getMilliseconds())
            .padStart(3, "0")
          : step < 60000 ? fmtReportClock(time) : fmtReportTime(time);
        ticks.push({time, label});
      }
      return ticks;
    }

    // Vertical gridlines + time labels along the x-axis, shared by every chart
    // so they line up. Drawn before the data so traces/marks sit on top.
    function drawReportTimeAxis(svg, pad, graphW, graphH, height, start, end) {
      let previousLabelEnd = -Infinity;
      for (const {time, label} of reportTimeTicks(start, end, graphW)) {
        const frac = (time - start) / (end - start);
        const x = pad.left + graphW * frac;
        svg.appendChild(svgNode("line", {
          x1: x.toFixed(1),
          y1: String(pad.top),
          x2: x.toFixed(1),
          y2: (pad.top + graphH).toFixed(1),
          class: "report-gridline",
        }));

        const half = label.length * REPORT_TICK_CHAR_PX / 2;
        const labelX = Math.min(x, pad.left + graphW + pad.right - half - 2);
        if (labelX - half < previousLabelEnd + 4) continue;
        svg.appendChild(svgText(label, labelX, height - 5, {"text-anchor": "middle"}));
        previousLabelEnd = labelX + half;
      }
    }

    function drawReportEventMarkers(svg, events, start, end, ranges,
                                    pad, graphW, graphH) {
      const markers = (events || []).map((event) => ({
        event,
        definition: reportEventDefs.find((item) => item.code === event.code),
      })).filter((marker) => marker.definition &&
        Number.isFinite(marker.event.t) &&
        marker.event.t >= start && marker.event.t <= end &&
        reportPointRangeIndex(marker.event.t, ranges) >= 0)
        .sort((a, b) => a.event.t - b.event.t);
      const laneLastX = [-Infinity, -Infinity, -Infinity];

      markers.forEach((marker) => {
        const x = pad.left + graphW *
          ((marker.event.t - start) / (end - start));
        let lane = laneLastX.findIndex((lastX) => x - lastX >= 12);
        if (lane < 0) {
          lane = laneLastX.indexOf(Math.min(...laneLastX));
        }
        laneLastX[lane] = x;

        svg.appendChild(svgNode("line", {
          x1: x.toFixed(1),
          y1: String(pad.top),
          x2: x.toFixed(1),
          y2: (pad.top + graphH).toFixed(1),
          stroke: marker.definition.color,
          "stroke-opacity": "0.9",
          "stroke-width": "1",
          "vector-effect": "non-scaling-stroke",
          "pointer-events": "none",
        }));

        const labelX = x + 3;
        const labelY = pad.top + 4 + lane * 18;
        svg.appendChild(svgText(marker.definition.key, labelX, labelY, {
          fill: marker.definition.color,
          "font-size": "9",
          "font-weight": "600",
          transform: "rotate(90 " + labelX.toFixed(1) + " " +
            labelY.toFixed(1) + ")",
          "pointer-events": "none",
        }));
      });
    }

    function attachReportCursor(svg, pad, graphH) {
      const cursor = svgNode("line", {
        x1: "0", x2: "0",
        y1: String(pad.top), y2: (pad.top + graphH).toFixed(1),
        stroke: "#7c8595", "stroke-width": "1", "stroke-dasharray": "3 3",
        "pointer-events": "none", visibility: "hidden",
      });
      svg.appendChild(cursor);
      svg._cursor = cursor;
      svg._timeTooltip = createReportTimeTooltip(svg);
    }

    function drawReportChart(svg,
                             seriesList,
                             events,
                             minY,
                             maxY,
                             start,
                             end,
                             ranges,
                             rangePending) {
      const box = reportSvgBox(svg, 150);
      if (!box) return false;
      const {width, height} = box;
      clearReportSvg(svg, width, height);

      const pad = {left: 44, right: 10, top: 12, bottom: 20};
      const graphW = width - pad.left - pad.right;
      const graphH = height - pad.top - pad.bottom;

      for (let i = 0; i <= 4; i++) {
        const y = pad.top + graphH * (i / 4);
        svg.appendChild(svgNode("line", {
          x1: String(pad.left),
          y1: y.toFixed(1),
          x2: String(width - pad.right),
          y2: y.toFixed(1),
          class: "report-gridline",
        }));
      }

      for (let i = 0; i <= 4; i++) {
        const value = maxY - (maxY - minY) * (i / 4);
        const label = i18n.numberMessage(value, Math.abs(value) >= 10 ? 0 : 1);
        svg.appendChild(svgText(label, pad.left - 6,
          pad.top + graphH * (i / 4) + 3, {"text-anchor": "end"}));
      }

      drawReportTimeAxis(svg, pad, graphW, graphH, height, start, end);

      seriesList.forEach((series) => {
        const points = Array.isArray(series.points) ? series.points : [];
        const isEnvelope = points.some((point) => point && point.envelope);
        if (!points.length || (!isEnvelope && !series.liveCsv && points.length < 2)) {
          return;
        }
        if (isEnvelope) {
          const flushSegment = (segment) => {
            if (!segment.length) return;
            const midParts = [];
            const barParts = [];
            let midStarted = false;
            segment.forEach((point) => {
              const pointEnd = Number.isFinite(point.end) ? point.end : point.t;
              const tMid = point.t + Math.max(0, pointEnd - point.t) / 2;
              const x = pad.left + graphW * ((tMid - start) / (end - start));
              const yMax = pad.top + graphH *
                (1 - (reportPointMax(point) - minY) / (maxY - minY));
              const yMin = pad.top + graphH *
                (1 - (reportPointMin(point) - minY) / (maxY - minY));
              const yMid = (yMax + yMin) / 2;
              barParts.push("M" + x.toFixed(1) + " " + yMax.toFixed(1) +
                "L" + x.toFixed(1) + " " + yMin.toFixed(1));
              midParts.push((midStarted ? "L" : "M") + x.toFixed(1) + " " +
                yMid.toFixed(1));
              midStarted = true;
            });
            if (barParts.length) {
              svg.appendChild(svgNode("path", {
                d: barParts.join(" "),
                fill: "none",
                stroke: series.color,
                "stroke-opacity": "0.55",
                "stroke-width": "1.15",
                "vector-effect": "non-scaling-stroke",
              }));
            }
            if (midParts.length > 1) {
              svg.appendChild(svgNode("path", {
                d: midParts.join(" "),
                fill: "none",
                stroke: series.color,
                "stroke-opacity": "0.95",
                "stroke-width": "1.25",
                "vector-effect": "non-scaling-stroke",
              }));
            }
          };
          let segment = [];
          let currentRange = -1;
          points.forEach((point) => {
            if (point && point.gap) {
              flushSegment(segment);
              segment = [];
              currentRange = -1;
              return;
            }
            const minValue = reportPointMin(point);
            const maxValue = reportPointMax(point);
            if (!Number.isFinite(point.t) ||
                !Number.isFinite(minValue) ||
                !Number.isFinite(maxValue)) {
              flushSegment(segment);
              segment = [];
              currentRange = -1;
              return;
            }
            const pointEnd = Number.isFinite(point.end) ? point.end : point.t;
            if (pointEnd < start || point.t > end) {
              flushSegment(segment);
              segment = [];
              currentRange = -1;
              return;
            }
            const visibleT = Math.max(point.t, start);
            const rangeIndex = reportPointRangeIndex(visibleT, ranges);
            if (rangeIndex < 0 || rangeIndex !== currentRange) {
              flushSegment(segment);
              segment = [];
              currentRange = rangeIndex;
            }
            if (rangeIndex < 0) return;
            segment.push({
              t: Math.max(point.t, start),
              end: Math.min(pointEnd, end),
              min: minValue,
              max: maxValue,
            });
          });
          flushSegment(segment);
          return;
        }
        const parts = [];
        let started = false;
        let currentRange = -1;
        points.forEach((point) => {
          if (point && point.gap) {
            started = false;
            currentRange = -1;
            return;
          }
          const pointValue = reportPointValue(point);
          if (!Number.isFinite(point.t) || !Number.isFinite(pointValue) ||
              point.t < start || point.t > end) {
            started = false;
            currentRange = -1;
            return;
          }
          const rangeIndex = reportPointRangeIndex(point.t, ranges);
          if (rangeIndex < 0) {
            started = false;
            currentRange = -1;
            return;
          }
          if (rangeIndex !== currentRange) {
            started = false;
            currentRange = rangeIndex;
          }
          const x = pad.left + graphW * ((point.t - start) / (end - start));
          const y = pad.top + graphH *
            (1 - (pointValue - minY) / (maxY - minY));
          parts.push((started ? "L" : "M") + x.toFixed(1) + " " +
            y.toFixed(1));
          if (!started && series.liveCsv) parts.push("h0");
          started = true;
        });
        if (!parts.length) return;
        svg.appendChild(svgNode("path", {
          d: parts.join(" "),
          fill: "none",
          stroke: series.color,
          "stroke-width": "1.5",
          "stroke-linecap": series.liveCsv ? "round" : "butt",
          "vector-effect": "non-scaling-stroke",
        }));
      });

      if (events.length && !onlyOximetryPlots()) {
        drawReportEventMarkers(svg, events, start, end, reportVisibleSessionRanges(), pad, graphW, graphH);
      }

      svg._geom = {pad, graphW, width, height};
      attachReportCursor(svg, pad, graphH);
      return true;
    }

    function drawReportEventFlags(svg, events, start, end, ranges) {
      const box = reportSvgBox(svg, 120);
      if (!box) return false;
      const {width, height} = box;
      clearReportSvg(svg, width, height);

      const pad = {left: 44, right: 10, top: 10, bottom: 18};
      const graphW = width - pad.left - pad.right;
      const graphH = height - pad.top - pad.bottom;
      const rowH = graphH / reportEventDefs.length;

      reportEventDefs.forEach((def, row) => {
        const y = pad.top + rowH * row;
        svg.appendChild(svgNode("rect", {
          x: String(pad.left),
          y: y.toFixed(1),
          width: graphW.toFixed(1),
          height: rowH.toFixed(1),
          fill: row % 2 ? "#0b1010" : "#0b140f",
        }));
        svg.appendChild(svgText(def.key, pad.left - 8,
          y + rowH * 0.65, {
            fill: "#9aa7bd",
            "text-anchor": "end",
          }));
      });

      drawReportTimeAxis(svg, pad, graphW, graphH, height, start, end);

      events.forEach((event) => {
        const def = reportEventDefs.find((item) => item.code === event.code);
        if (!def) return;
        const duration = Math.max(0, Number(event.duration || 0));
        const eventEnd = event.t + duration;
        const overlaps = duration > 0
          ? event.t < end && eventEnd > start
          : event.t >= start && event.t <= end;
        if (!overlaps) return;
        const visibleT = Math.max(event.t, start);
        if (reportPointRangeIndex(visibleT, ranges) < 0) return;
        const row = reportEventDefs.indexOf(def);
        const x = pad.left + graphW * ((visibleT - start) / (end - start));
        const y = pad.top + rowH * row + 2;
        const visibleEnd = duration > 0 ? Math.min(eventEnd, end) : visibleT;
        const visibleDuration = Math.max(0, visibleEnd - visibleT);
        const w = Math.max(2, graphW * (visibleDuration / (end - start)));
        svg.appendChild(svgNode("rect", {
          x: x.toFixed(1),
          y: y.toFixed(1),
          width: w.toFixed(1),
          height: Math.max(2, rowH - 4).toFixed(1),
          fill: def.color,
        }));
      });
      svg._geom = {pad, graphW, width, height};
      attachReportCursor(svg, pad, graphH);
      return true;
    }

    function fmtReportClock(ms) {
      const d = new Date(Number(ms));
      if (Number.isNaN(d.getTime())) return "--";
      return AirCANnect.format.pad2(d.getHours()) + ":" + AirCANnect.format.pad2(d.getMinutes()) + ":" +
        AirCANnect.format.pad2(d.getSeconds());
    }

    function fmtReportVal(v) {
      if (!Number.isFinite(v)) return "--";
      const digits = Math.abs(v) >= 10 ? 1 : 2;
      return i18n.number(v, digits, digits);
    }

    // Nearest point to time t (points sorted ascending). Returns null if the
    // closest sample is too far away (i.e. the cursor sits in a data gap).
    function nearestSeriesValue(points, t) {
      if (!points || !points.length) return null;
      let lo = 0;
      let hi = points.length - 1;
      while (lo < hi) {
        const mid = (lo + hi) >> 1;
        if (points[mid].t < t) lo = mid + 1; else hi = mid;
      }
      const dataPoint = (idx, step) => {
        for (let i = idx; i >= 0 && i < points.length; i += step) {
          const point = points[i];
          const value = reportPointValue(point);
          if (point && !point.gap && Number.isFinite(point.t) &&
              Number.isFinite(value)) {
            return point;
          }
        }
        return null;
      };
      let best = dataPoint(lo, 1) || dataPoint(lo - 1, -1);
      const left = dataPoint(lo - 1, -1);
      if (!best) return null;
      if (left && Math.abs(left.t - t) < Math.abs(best.t - t)) {
        best = left;
      }
      if (Math.abs(best.t - t) > 120000) return null;
      return reportPointValue(best);
    }

    // Mouse clientX over a chart svg -> time within its range (viewBox is
    // stretched to the CSS width via preserveAspectRatio=none).
    function reportCanvasTime(canvas, clientX) {
      const g = canvas._geom;
      const it = canvas._item;
      if (!g || !it || !g.graphW) return null;
      const rect = canvas.getBoundingClientRect();
      if (!rect.width || it.end <= it.start) return null;
      const logicalX = ((clientX - rect.left) / rect.width) * g.width;
      const frac = (logicalX - g.pad.left) / g.graphW;
      const t = it.start + frac * (it.end - it.start);
      return Math.max(it.start, Math.min(it.end, t));
    }

    function reportReadoutText(item, t) {
      if (item.type === "events") return fmtReportClock(t);
      const parts = [];
      (item.seriesList || []).forEach((s) => {
        const v = nearestSeriesValue(s.points, t);
        if (v != null) parts.push(s.label + " " + fmtReportVal(v));
      });
      return parts.join("   ");
    }

    function reportTimeToX(canvas, t) {
      const g = canvas._geom;
      const it = canvas._item;
      return g.pad.left + g.graphW * ((t - it.start) / (it.end - it.start));
    }

    function createReportTimeTooltip(svg) {
      const group = svgNode("g", {
        "pointer-events": "none",
        visibility: "hidden",
      });
      const rect = svgNode("rect", {
        x: "0",
        y: "0",
        width: "58",
        height: "16",
        rx: "2",
        ry: "2",
        fill: "#0b1020",
        "fill-opacity": "0.96",
        stroke: "#aeb8c8",
        "stroke-width": "1",
      });
      const text = svgText("00:00:00", 0, 0, {
        fill: "#f2f6fb",
        "font-size": "10",
        "font-family": "SF Mono, Consolas, monospace",
        "text-anchor": "middle",
      });
      group.appendChild(rect);
      group.appendChild(text);
      svg.appendChild(group);
      return {group, rect, text};
    }

    function hideReportTimeTooltip(canvas) {
      if (canvas._timeTooltip) {
        canvas._timeTooltip.group.setAttribute("visibility", "hidden");
      }
    }

    function updateReportTimeTooltip(canvas, x, t) {
      const tip = canvas._timeTooltip;
      const g = canvas._geom;
      if (!tip || !g) return;
      const label = fmtReportClock(t);
      const boxW = 58;
      const boxH = 16;
      const minCx = g.pad.left + boxW / 2;
      const maxCx = g.width - g.pad.right - boxW / 2;
      const cx = Math.max(minCx, Math.min(maxCx, x));
      const y = Math.max(g.pad.top + 2, g.height - boxH - 2);
      i18n.text(tip.text, label);
      tip.rect.setAttribute("x", (cx - boxW / 2).toFixed(1));
      tip.rect.setAttribute("y", y.toFixed(1));
      tip.text.setAttribute("x", cx.toFixed(1));
      tip.text.setAttribute("y", (y + 11).toFixed(1));
      tip.group.setAttribute("visibility", "visible");
    }

    // Item 6: one cursor time, drawn on every chart, with each header showing
    // that chart's value at the cursor.
    function updateReportHover() {
      const t = reportHoverTime ?? reportPinnedTime;
      reportDrawItems.forEach((item) => {
        const canvas = item.canvas;
        if (!canvas || !canvas._geom || !canvas._cursor) return;
        const inRange = t != null && t >= item.start && t <= item.end;
        if (!inRange) {
          canvas._cursor.setAttribute("visibility", "hidden");
          hideReportTimeTooltip(canvas);
          if (canvas._readout) i18n.text(canvas._readout, "");
          return;
        }
        const x = reportTimeToX(canvas, t);
        canvas._cursor.setAttribute("x1", x.toFixed(1));
        canvas._cursor.setAttribute("x2", x.toFixed(1));
        canvas._cursor.setAttribute("visibility", "visible");
        if (reportHoverTime != null) updateReportTimeTooltip(canvas, x, t);
        else hideReportTimeTooltip(canvas);
        if (canvas._readout) {
          i18n.text(canvas._readout, reportReadoutText(item, t));
        }
      });
    }

    function setReportPin(time) {
      reportPinnedTime = time;
      document.getElementById("reportClearPin").disabled = time == null;
      document.getElementById("reportPinTime").textContent =
        time == null ? "--:--:--" : fmtReportClock(time);
      updateReportHover();
    }

    function reportSelectionRect(canvas) {
      if (!canvas._selectionRect) {
        const rect = svgNode("rect", {
          fill: "#8b5cf633",
          stroke: "#8b5cf6",
          "stroke-width": "1",
          "pointer-events": "none",
          visibility: "hidden",
        });
        if (canvas._cursor && canvas._cursor.parentNode === canvas) {
          canvas.insertBefore(rect, canvas._cursor);
        } else {
          canvas.appendChild(rect);
        }
        canvas._selectionRect = rect;
      }
      return canvas._selectionRect;
    }

    function hideReportSelectionRects() {
      reportDrawItems.forEach((item) => {
        const canvas = item && item.canvas;
        if (canvas && canvas._selectionRect) {
          canvas._selectionRect.setAttribute("visibility", "hidden");
        }
      });
    }

    function updateReportSelectionRects() {
      if (!reportDrag || reportDrag.pinch) {
        hideReportSelectionRects();
        return;
      }
      const lo = Math.min(reportDrag.t0, reportDrag.t1);
      const hi = Math.max(reportDrag.t0, reportDrag.t1);
      reportDrawItems.forEach((item) => {
        const canvas = item && item.canvas;
        if (!canvas || !canvas._geom || item.end <= item.start) return;
        const g = canvas._geom;
        const rect = reportSelectionRect(canvas);
        const visibleLo = Math.max(lo, item.start);
        const visibleHi = Math.min(hi, item.end);
        if (visibleHi <= visibleLo) {
          rect.setAttribute("visibility", "hidden");
          return;
        }
        const x0 = reportTimeToX(canvas, visibleLo);
        const x1 = reportTimeToX(canvas, visibleHi);
        rect.setAttribute("x", Math.min(x0, x1).toFixed(1));
        rect.setAttribute("y", String(g.pad.top));
        rect.setAttribute("width", Math.abs(x1 - x0).toFixed(1));
        rect.setAttribute("height",
          (g.height - g.pad.top - g.pad.bottom).toFixed(1));
        rect.setAttribute("visibility", "visible");
      });
    }

    function reportFinishDrag(cancelled = false, loadRange = true) {
      if (!reportDrag) return;
      const drag = reportDrag;
      reportDrag = null;
      hideReportSelectionRects();
      drag.pointers?.forEach((_point, id) => {
        if (drag.canvas.hasPointerCapture(id)) drag.canvas.releasePointerCapture(id);
      });
      if (drag.pinch) {
        if (cancelled) reportZoom = drag.initialZoom;
        if (!reportZoom) {
          reportSeries = reportBaseSeries;
          reportEvents = reportBaseEvents;
        }
        updateRenderedReportRange(loadRange);
        return;
      }
      if (cancelled) return;

      const lo = Math.min(drag.t0, drag.t1);
      const hi = Math.max(drag.t0, drag.t1);
      if (hi > lo) {
        setReportZoomRange(lo, hi);
      }
    }

    function validReportRange(range) {
      return range && Number.isFinite(range.start) && Number.isFinite(range.end) &&
        range.end - range.start >= REPORT_MIN_ZOOM_MS;
    }

    function updateReportZoomControls() {
      const haveRange = validReportRange(reportRange());
      const zoomOut = document.getElementById("reportZoomOut");
      const zoomIn = document.getElementById("reportZoomIn");
      const zoomReset = document.getElementById("reportZoomReset");
      if (zoomOut) zoomOut.disabled = !reportZoom;
      if (zoomReset) zoomReset.disabled = !reportZoom;
      if (zoomIn) zoomIn.disabled = !haveRange;
      document.getElementById("reportPanLeft").disabled = !reportZoom;
      document.getElementById("reportPanRight").disabled = !reportZoom;
    }

    function setReportZoomRange(start, end, preview = false) {
      const bounds = reportRange();
      if (!validReportRange(bounds)) return false;
      let width = Math.max(REPORT_MIN_ZOOM_MS, end - start);
      const boundsWidth = bounds.end - bounds.start;
      if (width >= boundsWidth) {
        resetReportZoom();
        return true;
      }
      width = Math.min(width, boundsWidth);
      let center = start + (end - start) / 2;
      let lo = center - width / 2;
      let hi = center + width / 2;
      if (lo < bounds.start) {
        hi += bounds.start - lo;
        lo = bounds.start;
      }
      if (hi > bounds.end) {
        lo -= hi - bounds.end;
        hi = bounds.end;
      }
      lo = Math.max(bounds.start, lo);
      hi = Math.min(bounds.end, hi);
      if (hi - lo < REPORT_MIN_ZOOM_MS) return false;
      reportZoom = {start: lo, end: hi};
      if (!updateRenderedReportRange(!preview)) renderReportCharts();
      return true;
    }

    function zoomReportWindow(scale) {
      const base = reportZoom || reportRange();
      if (!validReportRange(base)) return;
      if (!reportZoom && scale > 1) return;
      const pinnedInView = reportPinnedTime != null &&
        reportPinnedTime >= base.start && reportPinnedTime <= base.end;
      const center = pinnedInView ? reportPinnedTime : (base.start + base.end) / 2;
      const width = (base.end - base.start) * scale;
      setReportZoomRange(center - width / 2, center + width / 2);
    }

    function panReportZoom(direction) {
      if (!reportZoom || !direction) return;
      const width = reportZoom.end - reportZoom.start;
      const shift = width * 0.25 * direction;
      setReportZoomRange(reportZoom.start + shift, reportZoom.end + shift);
    }

    function resetReportZoom() {
      if (!reportZoom) return;
      cancelReportRangeRequest();
      reportZoom = null;
      reportRangeView = null;
      reportRangeToken++;
      reportSeries = reportBaseSeries;
      reportEvents = reportBaseEvents;
      if (!updateRenderedReportRange()) renderReportCharts();
    }

    document.addEventListener("keydown", (ev) => {
      if (!AirCANnect.pages.isActive("report") || (!reportZoom && !reportDrag)) return;
      const tag = ev.target && ev.target.tagName ?
        ev.target.tagName.toLowerCase() : "";
      if (tag === "input" || tag === "textarea" || tag === "select" ||
          (ev.target && ev.target.isContentEditable)) {
        return;
      }
      if (ev.key === "ArrowLeft") {
        ev.preventDefault();
        panReportZoom(-1);
      } else if (ev.key === "ArrowRight") {
        ev.preventDefault();
        panReportZoom(1);
      } else if (ev.key === "Home" || ev.key === "Escape") {
        ev.preventDefault();
        reportFinishDrag(true, false);
        resetReportZoom();
      }
    });

    function attachReportChartPointer(canvas) {
      canvas.setAttribute("tabindex", "0");
      i18n.text(canvas, canvas._item?.key || i18n.message("report.chart"), "aria-label");
      const fraction = (x) => {
        const item = canvas._item;
        return (reportCanvasTime(canvas, x) - item.start) / (item.end - item.start);
      };
      const capture = (id) => {
        // A pointer can have been cancelled by the browser before capture.
        try { canvas.setPointerCapture(id); } catch (_) {}
      };
      let fromTouch = false;
      canvas.addEventListener("pointermove", (ev) => {
        const t = reportCanvasTime(canvas, ev.clientX);
        if (t == null) return;
        if (reportDrag) {
          const drag = reportDrag;
          if (drag.canvas !== canvas || !drag.pointers.has(ev.pointerId)) return;
          const dx = Math.abs(ev.clientX - drag.origin[0]);
          if (drag.pressPending) {
            const dy = Math.abs(ev.clientY - drag.origin[1]);
            if (Math.max(dx, dy) < drag.pressSlop) return;
            if (fromTouch && dy > dx) {
              reportFinishDrag(true);
              return;
            }
            drag.pressPending = false;
            if (fromTouch) capture(ev.pointerId);
          }
          drag.pointers.set(ev.pointerId, fraction(ev.clientX));
          if (drag.pinch) {
            const points = [...drag.pointers.values()];
            if (points.length !== 2) return;
            const {points: original, range} = drag.pinch;
            const distance = Math.abs(points[1] - points[0]);
            if (distance < 0.001 || Math.abs(original[1] - original[0]) < 0.001) return;
            const bounds = reportRange();
            const width = Math.max(REPORT_MIN_ZOOM_MS, Math.min(
              bounds.end - bounds.start, (range.end - range.start) *
                Math.abs(original[1] - original[0]) / distance));
            const anchor = range.start + (original[0] + original[1]) / 2 *
              (range.end - range.start);
            const start = anchor - (points[0] + points[1]) / 2 * width;
            setReportZoomRange(start, start + width, true);
          } else {
            drag.t1 = dx >= REPORT_RANGE_DRAG_PX ? t : drag.t0;
          }
          updateReportSelectionRects();
          return;
        }
        if (ev.pointerType === "touch") return;
        reportHoverTime = t;
        updateReportHover();
      });
      canvas.addEventListener("pointerleave", () => {
        if (reportDrag) return;
        reportHoverTime = null;
        updateReportHover();
      });
      canvas.addEventListener("pointerdown", (ev) => {
        const t = reportCanvasTime(canvas, ev.clientX);
        if (t == null || !canvas._geom || ev.button !== 0) return;
        if (reportDrag && (reportDrag.canvas !== canvas ||
            reportDrag.pointers.size >= 2 || reportDrag.pinch)) return;
        fromTouch = ev.pointerType === "touch";
        if (!fromTouch) {
          ev.preventDefault();
          capture(ev.pointerId);
        }
        canvas.focus({preventScroll: true});
        if (!reportDrag) reportDrag = {
          canvas, t0: t, t1: t, pointers: new Map(), initialZoom: reportZoom,
          origin: [ev.clientX, ev.clientY], pressPending: true,
          pressSlop: fromTouch ? REPORT_TOUCH_DRAG_PX : REPORT_RANGE_DRAG_PX,
        };
        reportDrag.pointers.set(ev.pointerId, fraction(ev.clientX));
        if (reportDrag.pointers.size === 2) {
          reportDrag.pinch = {points: [...reportDrag.pointers.values()],
            range: reportZoom || reportRange()};
          reportDrag.pressPending = false;
          reportDrag.pointers.forEach((_point, id) => capture(id));
          cancelReportRangeRequest();
          reportRangeView = null;
        }
        reportHoverTime = null;
        updateReportHover();
        updateReportSelectionRects();
      });
      canvas.addEventListener("pointerup", (ev) => {
        const drag = reportDrag;
        if (!drag || drag.canvas !== canvas || !drag.pointers.has(ev.pointerId)) return;
        drag.pointers.delete(ev.pointerId);
        if (canvas.hasPointerCapture(ev.pointerId)) canvas.releasePointerCapture(ev.pointerId);
        if (!drag.pointers.size) reportFinishDrag();

        if (drag.pressPending && Math.max(Math.abs(ev.clientX - drag.origin[0]),
            Math.abs(ev.clientY - drag.origin[1])) < drag.pressSlop) {
          setReportPin(drag.t0);
        }
      });
      const cancel = (ev) => {
        if (reportDrag?.canvas === canvas && reportDrag.pointers.has(ev.pointerId)) {
          reportFinishDrag(true);
        }
      };
      canvas.addEventListener("pointercancel", cancel);
      canvas.addEventListener("lostpointercapture", (ev) => {
        // Touch capture can transfer from a trace to its SVG mid-gesture.
        if (ev.target === canvas) cancel(ev);
      });
      canvas.addEventListener("dblclick", () => {
        if (fromTouch) return;
        reportFinishDrag(true, false);
        resetReportZoom();
      });
    }

    function drawReportItems() {
      reportDrawPending = false;
      let retry = false;
      reportDrawItems.forEach((item) => {
        if (!item || !item.canvas ||
            !document.body.contains(item.canvas)) {
          return;
        }
        if (item.type === "events") {
          retry = !drawReportEventFlags(item.canvas, item.events, item.start,
                                        item.end, item.ranges) || retry;
        } else {
          retry = !drawReportChart(item.canvas,
                                   item.seriesList,
                                   reportMarkersHidden.has(item.key)
                                     ? [] : item.events,
                                   item.minY,
                                   item.maxY,
                                   item.start,
                                   item.end,
                                   item.ranges,
                                   item.rangePending) || retry;
        }
      });
      updateReportHover();
      updateReportSelectionRects();
      if (retry && AirCANnect.pages.isActive("report")) {
        reportDrawRetryCount++;
        setTimeout(() => scheduleReportDraw(), 50);
      } else if (!retry) {
        reportDrawRetryCount = 0;
      }
    }

    function scheduleReportDraw() {
      if (!reportDrawItems.length || reportDrawPending) return;
      reportDrawPending = true;
      if (typeof requestAnimationFrame === "function") {
        requestAnimationFrame(drawReportItems);
      } else {
        setTimeout(drawReportItems, 0);
      }
    }

    function scheduleReportDrawAfterReveal() {
      if (typeof requestAnimationFrame === "function") {
        requestAnimationFrame(() => scheduleReportDraw());
      } else {
        setTimeout(() => scheduleReportDraw(), 0);
      }
    }

    function reportChartSeriesList(definition) {
      return (definition.series || [definition]).map((series) => ({
        label: series.label || definition.title,
        color: series.color || definition.color,
        liveCsv: !!oximetryView.tracks?.[series.key]?.some(t => t.file.csv_bytes),
        points: (reportSeries[series.key] || []).slice()
          .sort((a, b) => a.t - b.t),
      })).filter((series) => series.points.length > 0);
    }

    function reportChartExtent(definition, ranges) {
      const series = (definition.series || [definition]).map((item) => {
        const base = reportBaseSeries[item.key] || [];
        const source = base.length ? base : reportSeries[item.key] || [];
        return source.filter((point) =>
          point && !point.gap && reportPointOverlapsAnyRange(point, ranges));
      }).filter((points) => points.length > 0);
      return reportSeriesExtent(series);
    }

    function reportStatusBadge(text, title, key) {
      const retry = text === "unavailable";
      const badge = document.createElement(retry ? "button" : "span");
      badge.className = "report-res-badge";
      badge.dataset.state = text;
      if (retry) {
        badge.type = "button";
        badge.dataset.action = "report.retry-chart";
        badge.dataset.chart = key;
      }
      i18n.text(badge, i18n.message(retry ? "report.retry_chart" : "report.badge." + text));
      if (title) i18n.text(badge, title, "title");
      return badge;
    }

    function reportChartFailure(key) {
      const current = currentSignalStoreRangeKey();
      if (current && reportRangeView && reportRangeView.key === current &&
          reportRangeView.failedCharts &&
          reportRangeView.failedCharts.has(key)) {
        return reportRangeView.failedCharts.get(key);
      }
      return reportBaseChartFailures.get(key) || null;
    }

    function setReportItemLoading(item, loading, failure) {
      if (!item || !item.name) return;
      const collapsed = reportChartPreferences.collapsed.has(item.key);
      const text = !collapsed && failure ? "unavailable" :
        !collapsed && loading ? "loading" : "";
      const title = failure ? i18n.error(failure) : "";
      if (item.loadingBadge &&
          (item.loadingBadge.dataset.state !== text ||
           item.loadingBadge.title !== i18n.format(title))) {
        item.loadingBadge.remove();
        item.loadingBadge = null;
      }
      if (!text || item.loadingBadge) return;
      item.loadingBadge = reportStatusBadge(text, title, item.key);
      item.name.appendChild(item.loadingBadge);
    }

    function updateRenderedReportRange(loadRange = true) {
      const range = reportZoom || reportRange();
      if (!validReportRange(range) || !reportDrawItems.length) return false;

      if (reportZoom && loadRange) {
        ensureSignalStoreRangeLoaded(reportZoom.start, reportZoom.end);
      }
      const ranges = reportVisibleSessionRanges();
      reportDrawItems.forEach((item) => {
        item.events = reportEvents.slice();
        item.start = range.start;
        item.end = range.end;
        item.ranges = sourceRanges(item.key);

        const failure = reportChartFailure(item.key);
        const pending = !failure &&
          (!reportBaseLoadedCharts.has(item.key) ||
           (!!reportZoom && !signalStoreRangeChartReady(item.key)));
        if (item.type === "series") {
          const definition = reportChartDefinition(item.key);
          if (definition) {
            const extent = reportChartExtent(definition, item.ranges);
            item.seriesList = reportChartSeriesList(definition);
            item.minY = extent.min;
            item.maxY = extent.max;
          }
          item.rangePending = pending;
        }
        setReportItemLoading(item, pending, failure);
      });

      scheduleReportDraw();
      updateReportZoomControls();
      return true;
    }

    function updateRenderedReportChart(key) {
      const range = reportZoom || reportRange();
      if (!validReportRange(range)) return false;

      const ranges = reportVisibleSessionRanges();
      const failure = reportChartFailure(key);
      const pending = !failure &&
        (!reportBaseLoadedCharts.has(key) ||
         (!!reportZoom && !signalStoreRangeChartReady(key)));
      if (key === "events") {
        reportDrawItems.forEach((item) => {
          item.events = reportEvents.slice();
          if (item.type === "events") {
            item.start = range.start;
            item.end = range.end;
            item.ranges = ranges;
            setReportItemLoading(item, pending, failure);
          }
        });
        scheduleReportDraw();
        updateReportZoomControls();
        return reportDrawItems.length > 0;
      }

      const item = reportDrawItems.find((candidate) => candidate.key === key);
      const definition = reportChartDefinition(key);
      if (!definition) return false;
      if (!item || item.type !== "series") {
        return reportChartSeriesList(definition).length === 0;
      }

      const extent = reportChartExtent(definition, sourceRanges(key));
      const seriesList = reportChartSeriesList(definition);
      item.seriesList = seriesList;
      item.events = reportEvents.slice();
      item.minY = extent.min;
      item.maxY = extent.max;
      item.start = range.start;
      item.end = range.end;
      item.ranges = sourceRanges(key);
      item.rangePending = pending;
      setReportItemLoading(item, pending, failure);
      scheduleReportDraw();
      updateReportZoomControls();
      return true;
    }

    function renderReportEventFlags(container, range, ranges, definition) {
      // Stay visible if the night has events; do not vanish on an event-free zoom.
      const failure = reportChartFailure(definition.key);
      if (!((reportResult && reportResult.events_available) ||
            reportBaseEvents.length || failure)) {
        return;
      }
      const card = document.createElement("div");
      card.className = "report-chart";
      const title = document.createElement("div");
      title.className = "report-chart-title";
      const name = document.createElement("span");
      i18n.text(name, definition.title);
      let loadingBadge = null;
      const pending = !failure &&
        (!reportBaseLoadedCharts.has(definition.key) ||
         (reportZoom && !signalStoreRangeChartReady(definition.key)));
      if (!reportChartPreferences.collapsed.has(definition.key) &&
          (pending || failure)) {
        loadingBadge = reportStatusBadge(
          failure ? "unavailable" : "loading",
          failure ? i18n.error(failure) : "", definition.key);
        name.appendChild(loadingBadge);
      }
      title.appendChild(name);
      const readout = document.createElement("span");
      readout.className = "readout";
      title.appendChild(readout);
      const legend = document.createElement("span");
      legend.className = "value";
      reportEventDefs.forEach((def) => {
        const tag = document.createElement("span");
        tag.style.marginLeft = "10px";
        const dot = document.createElement("span");
        dot.className = "report-legend-dot";
        dot.style.background = def.color;
        tag.appendChild(dot);
        tag.appendChild(document.createTextNode(def.key));
        legend.appendChild(tag);
      });
      title.appendChild(legend);
      appendReportChartActions(title, definition.key);
      card.appendChild(title);
      if (reportChartPreferences.collapsed.has(definition.key)) {
        card.classList.add("collapsed");
        container.appendChild(card);
        return;
      }

      const canvas = document.createElementNS(SVG_NS, "svg");
      canvas.style.height = "120px";
      card.appendChild(canvas);
      container.appendChild(card);
      const item = {
        key: definition.key,
        type: "events",
        canvas,
        name,
        loadingBadge,
        events: reportEvents.slice(),
        start: range.start,
        end: range.end,
        ranges: ranges,
      };
      reportDrawItems.push(item);
      canvas._item = item;
      canvas._readout = readout;
      attachReportChartPointer(canvas);
      observeReportCanvas(canvas);
    }

    function renderReportCharts() {
      const container = document.getElementById("reportCharts");
      if (!container) return;
      disconnectReportResizeObserver();
      i18n.text(container, "");
      reportDrawItems = [];
      reportDrawPending = false;
      reportDrawRetryCount = 0;
      if (!reportResult ||
          (reportResult.state !== "ready" && reportResult.state !== "partial")) {
        updateReportZoomControls();
        return;
      }
      if (reportResult.state === "partial") {
        const pnote = document.createElement("div");
        pnote.className = "report-chart-note";
        i18n.text(pnote, i18n.message("report.incomplete_hint"));
        container.appendChild(pnote);
      }
      const range = reportZoom || reportRange();
      if (!(range.end > range.start)) {
        updateReportZoomControls();
        return;
      }
      if (reportZoom) {
        ensureSignalStoreRangeLoaded(reportZoom.start, reportZoom.end);
      }
      const sessionRanges = reportVisibleSessionRanges();

      // Map each signal name -> whether it fell back to the low-res 1-min trend
      // (high-res aged out); used to badge the affected charts.
      const lowResByName = {};
      (reportResult.stream_details || []).forEach((s) => {
        if (s && s.name) lowResByName[s.name] = !!s.low_res;
      });

      const chartByKey = new Map(reportChartDefs.map((definition) =>
        [definition.key, definition]));
      reportChartPreferences.order.forEach((key) => {
        if (reportChartIsHidden(key)) return;
        const def = chartByKey.get(key);
        if (!def) return;
        if (onlyOximetryPlots() && (!oximetryChannels.includes(key) || !reportSignalTracks(key).length)) return;
        if (def.type === "events") {
          renderReportEventFlags(container, range, sessionRanges, def);
          return;
        }

        const seriesDefs = def.series || [def];
        const availableParts = signalStoreChartParts(def);
        const seriesList = reportChartSeriesList(def);
        const collapsed = reportChartPreferences.collapsed.has(def.key);
        const failure = reportChartFailure(def.key);
        const basePending = !collapsed && availableParts.length > 0 &&
          !reportBaseLoadedCharts.has(def.key) && !failure;
        if (!seriesList.length && !basePending) {
          if (def.optional && !availableParts.length) return;

          // Expected signal with no data: high-res aged out on the device
          // (best-effort night) or not yet backfilled. Show a labelled
          // placeholder instead of silently dropping the chart.
          const card = document.createElement("div");
          card.className = "report-chart report-chart-empty";
          const ctitle = document.createElement("div");
          ctitle.className = "report-chart-title";
          const cname = document.createElement("span");
          i18n.text(cname, def.title);
          ctitle.appendChild(cname);
          const cnote = document.createElement("span");
          cnote.className = "report-chart-note";
          if (!collapsed && failure) {
            cname.appendChild(reportStatusBadge(
              "unavailable", i18n.error(failure), def.key));
          } else if (!collapsed && availableParts.length &&
              !reportBaseLoadedCharts.has(def.key)) {
            i18n.text(cnote, i18n.message("report.badge.loading"));
          } else if (!collapsed) {
            i18n.text(cnote, reportResult && reportResult.missing_required > 0
                ? i18n.message("report.backfilling")
                : i18n.message("report.not_retained"));
          }
          if (!collapsed && cnote.textContent) ctitle.appendChild(cnote);
          appendReportChartActions(ctitle, def.key);
          card.appendChild(ctitle);
          if (reportChartPreferences.collapsed.has(def.key)) {
            card.classList.add("collapsed");
          } else if (availableParts.length && !failure &&
                     !reportBaseLoadedCharts.has(def.key)) {
            const placeholder = document.createElement("div");
            placeholder.className = "report-chart-placeholder";
            card.appendChild(placeholder);
          }
          container.appendChild(card);
          return;
        }
        const chartRanges = sourceRanges(key);
        const extent = reportChartExtent(def, chartRanges);

        const card = document.createElement("div");
        card.className = "report-chart";
        const title = document.createElement("div");
        title.className = "report-chart-title";
        const name = document.createElement("span");
        i18n.text(name, def.title);
        const rangePending = !collapsed && !failure && !!reportZoom &&
          !signalStoreRangeChartReady(def.key);
        let loadingBadge = null;
        if (basePending || rangePending || (!collapsed && failure)) {
          loadingBadge = reportStatusBadge(
            failure ? "unavailable" : "loading",
            failure ? i18n.error(failure) : "", def.key);
          name.appendChild(loadingBadge);
        }
        if (!oximetryView.tracks?.[key] && seriesDefs.some((sd) => lowResByName[sd.key])) {
          const badge = document.createElement("span");
          badge.className = "report-res-badge";
          i18n.text(badge, "1-min");
          i18n.text(badge, i18n.message("report.low_resolution"), "title");
          name.appendChild(badge);
        }
        title.appendChild(name);
        const readout = document.createElement("span");
        readout.className = "readout";
        title.appendChild(readout);
        const legend = document.createElement("span");
        legend.className = "value";
        seriesList.forEach((series) => {
          const tag = document.createElement("span");
          tag.style.marginLeft = "10px";
          const dot = document.createElement("span");
          dot.className = "report-legend-dot";
          dot.style.background = series.color;
          tag.appendChild(dot);
          const label = document.createElement("span");
          i18n.text(label, series.label);
          tag.appendChild(label);
          legend.appendChild(tag);
        });
        if (def.unit) {
          const unit = document.createElement("span");
          unit.style.marginLeft = "8px";
          unit.style.color = "var(--muted)";
          i18n.text(unit, def.unit);
          legend.appendChild(unit);
        }
        title.appendChild(legend);
        appendReportChartActions(title, def.key);
        card.appendChild(title);
        if (reportChartPreferences.collapsed.has(def.key)) {
          card.classList.add("collapsed");
          container.appendChild(card);
          return;
        }

        const canvas = document.createElementNS(SVG_NS, "svg");
        card.appendChild(canvas);
        container.appendChild(card);
        const item = {
          key: def.key,
          type: "series",
          canvas,
          name,
          loadingBadge,
          seriesList,
          events: reportEvents.slice(),
          minY: extent.min,
          maxY: extent.max,
          start: range.start,
          end: range.end,
          ranges: chartRanges,
          rangePending,
        };
        reportDrawItems.push(item);
        canvas._item = item;
        canvas._readout = readout;
        attachReportChartPointer(canvas);
        observeReportCanvas(canvas);
      });
      drawReportItems();
      updateReportZoomControls();
    }

    const reportMetricTiles = [
      {key: "duration", label: i18n.message("report.therapy_time"), unit: "", color: "#7dd3fc", scale: 1},
      {key: "ahi", label: "AHI", unit: "/h", color: "#c084fc", scale: 1},
      {key: "pressure", label: i18n.message("report.pressure_mean"), unit: "cmH2O", color: "#34d399", scale: 1},
      {key: "leak", label: i18n.message("report.leak_mean"), unit: "L/min", color: "#fb923c", scale: 1},
      {key: "tidal_volume", label: i18n.message("report.vt_mean"), unit: "mL", color: "#f0abfc", scale: 1000},
      {key: "minute_ventilation", label: i18n.message("report.mv_mean"), unit: "L/min", color: "#a78bfa", scale: 1},
    ];
    let reportHistoryMetric = "";

    function reportNumber(value) {
      return value !== null && value !== undefined && Number.isFinite(Number(value))
        ? Number(value) : null;
    }

    function reportStatistics(result) {
      const stats = {...(result && result.statistics || {})};
      const legacy = {
        pressure: ["average_pressure", "ipap_50", "ipap_95"],
        leak: ["average_leak", "leak_50", "leak_95"],
        tidal_volume: [null, "tidal_volume_50", "tidal_volume_95"],
        respiratory_rate: [null, "respiratory_rate_50", "respiratory_rate_95"],
        minute_ventilation: [null, "minute_ventilation_50", "minute_ventilation_95"],
        spo2: [null, "spo2_median", null],
      };
      Object.entries(legacy).forEach(([key, fields]) => {
        if (stats[key]) return;
        const values = fields.map((field) => reportNumber(result && field ? result[field] : null));
        if (values.some((value) => value !== null)) {
          stats[key] = {mean: values[0], median: values[1], p95: values[2]};
        }
      });
      Object.entries(result && result.daily_statistics || {}).forEach(([key, stat]) => {
        if (!(result.statistics && result.statistics[key])) stats[key] = {...stats[key], ...stat};
      });
      return stats;
    }

    function clearOximetryView() {
      oximetryController?.abort();
      oximetryView = {source:"", files:[], options:[], series:{}, night:null};
    }

    function oximetryRecordingKey(file) {
      return JSON.stringify([file.device, file.source, file.id, file.start]);
    }

    function selectedOxiRecordings() {
      const records = oximetryView.selectors || [];
      const chosen = reportSummaryScope === "night"
        ? records.filter(r => !reportHiddenOxi.has(r.key))
        : records.filter(r => reportSelectedOxi.has(r.key));
      return !chosen.length && reportResult?.oximetryOnly ? records : chosen;
    }

    function mergeReportRanges(ranges) {
      const merged = [];
      for (const range of ranges.sort((a, b) => a.start - b.start)) {
        const prev = merged.at(-1);
        if (prev && prev.end >= range.start) prev.end = Math.max(prev.end, range.end);
        else merged.push({start: range.start, end: range.end});
      }
      return merged;
    }

    function selectedSignalRanges() {
      return mergeReportRanges([...reportVisibleSessionRanges(), ...selectedOxiRecordings()]);
    }

    function showingOnlyOximetry() {
      return reportResult?.oximetryOnly || (reportSummaryScope === "sessions" && onlyOximetryPlots());
    }

    function onlyOximetryPlots() {
      return reportResult?.oximetryOnly || (reportResult?.sessions?.length > 0 &&
        reportHiddenSessions.size === reportResult.sessions.length);
    }

    function sourceRanges(key) {
      if (oximetryView.source && oximetryChannels.includes(key)) {
        return selectedSignalRanges();
      }
      return reportVisibleSessionRanges();
    }

    function oximetryFileEnd(file) {
      return file.end ?? file.start + file.count * file.step;
    }

    async function sourcePlane(track, args, signal, block) {
      const f = track.file;
      const params = new URLSearchParams({part:"signal", night:track.view.night.id,
        slice:f.day, noon:f.noon, end:f.next_noon, source:f.source, id:f.id, start:f.start, mtime:f.modified,
        size:f.size || f.csv_bytes || 40 + f.count * 5, ...args});
      const key = (f.csv_bytes ? "source-plane-live-ms:" : "source-plane-2:") + params;
      if (track.view !== oximetryView) throw new DOMException("Source changed", "AbortError");
      const url = "/api/report/plot?" + params;
      const needed = (tracks, from, to) => tracks.some(t => {
        if (t.file !== f || t.from >= to || t.to <= from) return false;
        const raw = to - from <= SIGNAL_STORE_RAW_CURVE_MAX_SPAN_MS;
        if (!raw) return args.level === "10s" && t.channel === args.channel;
        return block && block[2] < Math.min(to, t.to) && block[3] > Math.max(from, t.from) &&
          !t.fallback?.get(block)?.[t.channel];
      });

      return shareReportBlock(url, signal, needed, async signal => {
        const saved = (await readReportCache([key])).get(key)?.body;
        signal.throwIfAborted();
        if (saved instanceof ArrayBuffer) return saved;
        const res = await AirCANnect.http.request(url, {signal});
        if (!res.ok) throw new Error(AirCANnect.http.responseError(await res.text(),res.status));
        const body = await res.arrayBuffer();
        signal.throwIfAborted();
        void writeReportCache([{key,value:{body},bytes:body.byteLength}]);
        return body;
      });
    }

    async function visitSourceRows(track, block, signal, visit) {
      const [first, count] = block;
      for (let offset = 0; offset < count; offset += 4096) {
        const n = Math.min(4096, count-offset);
        const data = new DataView(await sourcePlane(track, {level:"raw",first:first+offset,count:n}, signal, block));
        signal.throwIfAborted();
        if (data.byteLength !== n*16) throw new Error("incomplete_signal_block");
        for (let i = 0; i < data.byteLength; i += 16) {
          const t = track.file.start + data.getUint32(i,true);
          visit(t,[data.getInt16(i+4,true),data.getInt16(i+6,true),data.getInt16(i+8,true),data.getFloat32(i+12,true)],
            track.file.step || data.getUint16(i+10,true));
        }
      }
    }

    async function loadSourceTrack(track, lo, hi, context) {
      const points = [], index = track.index;
      const from = Math.max(track.from,lo), to = Math.min(track.to,hi);
      if (from >= to) return points;
      const raw = hi-lo <= SIGNAL_STORE_RAW_CURVE_MAX_SPAN_MS &&
        (context.detail || track.view.smallOverview);
      if (!raw) {
        const blockBytes = SIGNAL_STORE_BLOCK_MS / 10000 * 4;
        let bytes;
        const replacements = track.overview?.[track.channel];
        for (let i=0; i<index.slots; ++i) {
          const block = index.first + i * SIGNAL_STORE_BLOCK_MS;
          if (block >= to || block + SIGNAL_STORE_BLOCK_MS <= from) continue;
          bytes ||= await sourcePlane(track,{level:"10s",channel:track.channel},context.signal);
          if (bytes.byteLength !== index.slots * blockBytes) throw new Error("incomplete_signal_plane");
          const part = decodeSignalStoreBlock(bytes,i*blockBytes,track,{name:"10s",interval:10000},
            block,blockBytes,from,to);
          appendSignalStorePoints(points,replacements ? part.filter(p=>!replacements.has(p.t)) : part,
            Math.max(block,from));
        }
        for (const p of replacements?.values() || [])
          if (p && p.t < to && p.end > from) points.push(p);
        return points;
      }
      for (const b of index.blocks) {
        if (b[3]<=from || b[2]>=to) continue;
        const remaining=track.fallback?.get(b)?.[track.channel];
        if (remaining) {
          for (const p of remaining) {
            if (p.t<to && p.end>from)
              points.push({t:Math.max(from,p.t),end:Math.min(to,p.end),value:p.value});
          }
          continue;
        }
        await visitSourceRows(track,b,context.signal,(t,values,dur) => {
          if (t + dur <= from || t >= to) return;
          const value = values[track.channel];
          if (value >= 0) points.push({t:Math.max(from,t),end:Math.min(to,t+dur),value});
        });
      }
      return points;
    }

    async function addSourceBlockHistograms(record, blocks, add) {
      for (let i = 0; i < blocks.length;) {
        const offset = blocks[i][4];
        let length = blocks[i++][5];
        while (i < blocks.length && blocks[i][4] === offset+length &&
               length+blocks[i][5] <= 65536) length += blocks[i++][5];

        const bytes = new Uint8Array(length);
        for (let at=0; at<length; at+=65536) {
          const n = Math.min(length-at,65536);
          const data = await sourcePlane(record,
            {level:"histogram",offset:offset+at,bytes:n},record.view.signal);
          if (data.byteLength !== n) throw new Error("incomplete_signal_histogram");
          bytes.set(new Uint8Array(data),at);
        }
        const data = new DataView(bytes.buffer);
        for (let pos=0; pos<length;) {
          const header = pos;
          pos += 16;
          for (let c=0; c<4; ++c) {
            const entries = data.getUint32(header+4*c,true);
            for (let j=0; j<entries; ++j, pos+=8)
              add(c,data.getFloat32(pos,true),data.getUint32(pos+4,true),offset+header);
          }
        }
      }
    }

    async function sourceStatistics(view,ranges) {
      const counts = oximetryChannels.map(() => new Map());
      for (const record of view.records) {
        const add = (c,v,n) => { if (v >= 0 && n) counts[c].set(v,(counts[c].get(v)||0)+n); };
        const clips = ranges.map(r => ({start:Math.max(r.start,record.from),end:Math.min(r.end,record.to)}))
          .filter(r => r.start < r.end);
        const covered = b => clips.some(r => b[2]>=r.start && b[3]<=r.end);
        let direct = record.index.blocks.every(covered) ? record.file.channels : 0;
        if (direct && record.overview)
          record.overview.forEach((bins,c) => { if (bins.size) direct &= ~(1<<c); });
        record.index.histogram.forEach((bins,c) => {
          if (!(direct & (1<<c))) return;
          for (let i=0; i<bins.length; i+=2) add(c,Math.fround(bins[i]),bins[i+1]);
        });
        if (direct === record.file.channels) continue;

        const full = [], masks = new Map();
        for (const b of record.index.blocks) {
          if (!clips.some(r => b[2]<r.end && b[3]>r.start)) continue;
          const fallback=record.fallback?.get(b);
          if (fallback) {
            masks.set(b[4],fallback);
            fallback.forEach((remaining,c) => {
              for (const p of remaining || []) {
                for (const r of clips)
                  add(c,p.value,Math.max(0,Math.min(p.end,r.end)-Math.max(p.t,r.start)));
              }
            });
            if (fallback.every((v,c) => v || !((record.file.channels & ~direct) & (1<<c)))) continue;
          }
          if (covered(b)) full.push(b);
          else {
            await visitSourceRows(record,b,view.signal,(t,values,dur) => {
              const n = clips.reduce((n,r) => n+Math.max(0,
                Math.min(r.end,t+dur)-Math.max(r.start,t)),0);
              values.forEach((v,c) => { if (!(direct & (1<<c)) && !fallback?.[c]) add(c,v,n); });
            });
          }
        }
        await addSourceBlockHistograms(record,full,(c,v,n,offset) => {
          if (!(direct & (1<<c)) && !masks.get(offset)?.[c]) add(c,v,n);
        });
      }
      const stats = {};
      counts.forEach((bins,c) => {
        const values = [...bins.keys()].sort((a,b) => a-b);
        if (!values.length) return;
        let sum=0,total=0;
        for (const [v,n] of bins) { sum+=v*n; total+=n; }
        const valueAtRank = rank => {
          let n = 0;
          return values.find(v => (n += bins.get(v)) > rank);
        };
        const percentile = percent => {
          const rank = (total - 1) * percent;
          const lo = valueAtRank(Math.floor(rank / 100));
          const fraction = (rank % 100) / 100;
          return fraction ? lo + fraction * (valueAtRank(Math.ceil(rank / 100)) - lo) : lo;
        };
        stats[oximetryChannels[c]] = {min:values[0],max:values.at(-1),mean:sum/total,
          median:percentile(50),p95:percentile(95)};
      });
      return stats;
    }

    function refreshSourceStatistics(view) {
      if (!view.ready) return;
      const ranges = reportSummaryScope === "sessions" ? selectedSignalRanges() : [view.night];
      const key = ranges.map(r => r.start+":"+r.end).join(",");
      if (view.statsKey === key) return;
      view.statsKey = key;
      view.stats = {};
      sourceStatistics(view,ranges).then(stats => {
        if (oximetryView !== view || view.statsKey !== key) return;
        view.stats = stats;
        renderReportSummary();
      }).catch(error => {
        if (!view.signal.aborted && oximetryView === view)
          AirCANnect.ui.message("reportMsg",i18n.error(error),false,true);
      });
    }

    function nightOximetryFiles(night) {
      return (reportSummary?.oximetry || []).filter(r => r.channels &&
        Math.max(r.start,r.noon,night.start)<Math.min(oximetryFileEnd(r),r.next_noon,night.end))
        .sort((a,b) => a.start-b.start || a.noon-b.noon || a.id.localeCompare(b.id));
    }

    // Yield both measured spans and uncovered gaps, clipped to the request.
    function visitLiveCoverage(spans, start, end, visit) {
      let lo = 0, hi = spans.length;
      while (lo < hi) {
        const mid = (lo+hi) >>> 1;
        if (spans[mid].end <= start) lo = mid+1;
        else hi = mid;
      }
      let at = start;
      for (let i=lo; i<spans.length && spans[i].start<end; ++i) {
        const s = spans[i];
        if (at < s.start) visit(at,s.start,0);
        at = Math.min(s.end,end);
        visit(Math.max(start,s.start),at,s.mask);
      }
      if (at < end) visit(at,end,0);
    }

    function includeOximetryExtrema(point, min, max) {
      point.min = Math.min(point.min,min);
      point.max = Math.max(point.max,max);
      point.value = (point.min+point.max)/2;
    }

    // Keep native histograms and tiles for whole blocks. Only a partially
    // covered BIN channel needs its remaining sample intervals materialized.
    async function prepareRingFallback(view) {
      const rings = view.records.filter(r => r.file.step);
      const live = view.records.filter(r => !r.file.step &&
        rings.some(b => b.from < r.to && r.from < b.to));
      if (!live.length) return;

      const spans = [];
      for (const r of live) {
        const mark = (lo,hi,mask) => {
          const start = Math.max(lo,r.from), end = Math.min(hi,r.to);
          if (!mask || start>=end) return;
          const last = spans.at(-1);
          if (last?.end===start && last.mask===mask) last.end=end;
          else spans.push({start,end,mask});
        };
        for (const b of r.index.blocks) {
          if (!rings.some(k => k.from < b[3] && b[2] < k.to)) continue;
          if (b[6]) {
            const base = r.index.first, runs = b[6];
            for (let i=0; i<runs.length; i+=3)
              mark(base+runs[i],base+runs[i+1],runs[i+2]);
          } else {
            await visitSourceRows(r,b,view.signal,(t,vs,dur) =>
              mark(t,t+dur,vs.reduce((m,v,c) => v>=0 ? m | (1<<c) : m,0)));
          }
        }
      }

      for (const r of rings) {
        const bins = oximetryChannels.map(() => new Map());
        visitLiveCoverage(spans,r.from,r.to,(lo,hi,mask) => {
          if (!(mask & r.file.channels)) return;
          for (let cell=Math.floor(lo/10000)*10000; cell<hi; cell+=10000)
            bins.forEach((map,c) => { if (mask & (1<<c)) map.set(cell,null); });
        });
        r.overview = bins;
        for (const block of r.index.blocks)
          await prepareFallbackBlock(r,block,spans);
      }
    }

    async function prepareFallbackBlock(record, block, spans) {
      const start = Math.max(block[2],record.from), end = Math.min(block[3],record.to);
      if (start >= end) return;

      let any = 0, all = record.file.channels;
      visitLiveCoverage(spans,start,end,(_lo,_hi,mask) => {
        any |= mask;
        all &= mask;
      });

      // A 4-second memory sample can cross a tile boundary. Rebuild the
      // entire affected 10-second cell, including the adjacent block.
      const left = Math.floor(start/10000)*10000, right = Math.floor((end-1)/10000)*10000;
      record.overview.forEach((map,c) => { if (map.has(left) || map.has(right)) any |= 1<<c; });
      any &= record.file.channels;
      if (!any) return;

      const fallback = oximetryChannels.map((_,c) => any & (1<<c) ? [] : null);
      (record.fallback ||= new Map()).set(block,fallback);
      const partial = any & ~all;
      if (!partial) return;

      // Ring samples have a fixed cadence. Skip a block's raw prefix or
      // suffix if only a small gap needs filling.
      let lo = end, hi = start;
      visitLiveCoverage(spans,start,end,(from,to,mask) => {
        if (partial & ~mask) { lo = Math.min(lo,from); hi = to; }
      });
      const {step} = record.file;
      const blockTime = record.file.start + Math.floor((block[2]-record.file.start)/step)*step;
      const offset = Math.floor((lo-blockTime)/step);
      const count = Math.min(block[1],Math.ceil((hi-blockTime)/step))-offset;

      await visitSourceRows(record,[block[0]+offset,count],record.view.signal,(t,values) => {
        visitLiveCoverage(spans,Math.max(t,start),Math.min(t+step,end),(at,until,mask) => {
          const keep = partial & ~mask;
          values.forEach((value,c) => {
            if (!(keep & (1<<c)) || value<0) return;
            const points = fallback[c], last = points.at(-1);
            if (last?.end===at && last.t>=t) last.end=until;
            else points.push({t:at,end:until,value});

            const map = record.overview[c];
            for (let cell=Math.floor(at/10000)*10000; cell<until; cell+=10000) {
              if (!map.has(cell)) continue;
              const p = map.get(cell);
              if (p) includeOximetryExtrema(p,value,value);
              else map.set(cell,{t:cell,end:cell+10000,min:value,max:value,value,envelope:true});
            }
          });
        });
      });
    }

    async function selectOximetrySource(night, token, signal, requested, files = nightOximetryFiles(night),
                                        concurrency = 3) {
      const sources = [...new Set(files.map(f => f.device))];
      const sameNight = oximetryView.night?.id === night.id;
      let sa2 = !!(reportResult?.statistics?.spo2 || reportResult?.statistics?.pulse);
      if (sameNight && oximetryView.source) sa2 ||= oximetryView.sa2;
      else if (!sa2 && sources.length && !night.oximetryOnly) {
        for (const key of ["spo2","pulse"]) {
          if (!reportSignalTracks(key).some(t => t.validSamples > 0n)) continue;
          await loadSignalStoreBaseChart(key, token, signal);
          if (reportBaseSeries[key]?.some(p => reportPointValue(p)>0 &&
              reportPointValue(p)<=(key==="spo2"?100:254))) { sa2 = true; break; }
        }
      }
      if (signal.aborted || token !== reportLoadToken) return;
      const options = sa2 && sources.length ? ["",...sources] : sources;
      const preferred = requested ?? oximetryPreference.get(night.id) ??
        files.find(f => reportSelectedOxi.has(oximetryRecordingKey(f)))?.device;
      const source = options.includes(preferred) ? preferred : options[0] || "";
      const previous = oximetryView.source;
      const view = {night,source,sa2,files:files.filter(f=>f.device===source),options,records:[],
        tracks:{},signal};
      oximetryView = view;
      const picker = document.getElementById("reportOximetrySource");
      if (picker) {
        picker.replaceChildren(...options.map(s => {
          const ring = files.find(f => f.device===s && !f.csv_bytes);
          const label = !s ? "SA2" : s==="udp" ? "UDP" : ring ? "O2Ring · "+(ring.serial || ring.source) :
            s.startsWith("ble-") ? "BLE · "+s.slice(4).match(/../g).join(":") : s;
          return new Option(label,s);
        }));
        picker.value=source; picker.disabled=options.length<2;
      }
      if (!previous && !source) return;
      cancelReportRangeRequest();
      reportRangeView = null;
      for (const key of oximetryChannels) {
        delete reportSeries[key]; delete reportBaseSeries[key];
        reportBaseLoadedCharts.delete(key);
        reportBaseChartPromises.delete(key);
      }

      const therapy = mergeReportRanges(reportSessionRanges());
      const recordings = new Map();
      const covered = new Map();
      for (const f of view.files) {
        const start = Math.max(night.start, f.start, f.noon);
        const end = Math.min(night.end, oximetryFileEnd(f), f.next_noon);
        if (start >= end) continue;
        const key = oximetryRecordingKey(f);
        const previous = recordings.get(key);
        recordings.set(key, {key, start: Math.min(start, previous?.start ?? start),
          end: Math.max(end, previous?.end ?? end)});

        const from = Math.max(covered.get(!!f.step) ?? start, start), to = end;
        if (to<=from) continue;
        covered.set(!!f.step,to);
        const record = {file:f,view,from,to};
        view.records.push(record);
      }
      view.selectors = [...recordings.values()].filter(r =>
        !therapy.some(t => t.start <= r.start && t.end >= r.end));

      try { await runReportFetchJobs(view.records.map(record => async () => {
        const bytes = await sourcePlane(record,{level:"index"},signal);
        record.index = JSON.parse(new TextDecoder().decode(bytes));
      }),concurrency); } catch (error) {
        if (signal.aborted || oximetryView !== view) return;
        throw error;
      }
      if (signal.aborted || oximetryView!==view || token!==reportLoadToken) return;
      const rows=view.records.reduce((n,r) => n+r.index.blocks.reduce((s,b)=>s+b[1],0),0);
      view.smallOverview=rows <= Math.min(signalStoreChartWidth()*2,SIGNAL_STORE_RAW_CURVE_MAX_BYTES/16);
      await prepareRingFallback(view);
      if (signal.aborted || oximetryView!==view || token!==reportLoadToken) return;
      for (const record of view.records) {
        oximetryChannels.forEach((key,channel) => {
          if (!(record.file.channels & (1<<channel))) return;
          (view.tracks[key] ||= []).push({...record,channel,missingValue:-32768,
            scale:channel===3?.01:1,offset:channel===3?327.67:0});
        });
      }
      view.ready = true;
      refreshSourceStatistics(view);
      await runReportFetchJobs(oximetryChannels.filter(k => reportSignalTracks(k).length &&
        !reportChartIsHidden(k) && !reportChartPreferences.collapsed.has(k))
        .map(k => () => loadSignalStoreBaseChart(k,token,signal)),concurrency);
    }

    function reportMetricValue(metric, result, selected) {
      if (metric.key === "duration") {
        return reportNumber(result ? result.duration_min : selected && selected.duration_min);
      }
      if (metric.key === "ahi") return reportNumber(result && result.ahi);
      const stat = reportStatistics(result)[metric.key];
      return stat ? reportNumber(stat.mean) : null;
    }

    function formatReportMetric(metric, value, delta = false) {
      if (value === null) return "--";
      const scaled = Math.abs(value * metric.scale);
      const text = metric.key === "duration"
        ? (Math.round(scaled) === 0 ? "0m" : fmtMinutes(Math.round(scaled)))
        : i18n.numberMessage(scaled, metric.scale === 1000 ? 0 : 2,
          metric.scale === 1000 ? 0 : 2);
      const sign = delta ? value < 0 ? "−" : value > 0 ? "+" : "" : value < 0 ? "−" : "";
      return i18n.join([sign, text]);
    }

    function reportTrend(metric, selected, value) {
      if (!selected || !/^\d{8}$/.test(selected.id)) return {points: [], mean: null, count: 0};
      const end = Date.UTC(+selected.id.slice(0, 4), +selected.id.slice(4, 6) - 1,
        +selected.id.slice(6, 8));
      const nights = reportTrendByDay;
      const metricIndex = reportMetricTiles.indexOf(metric) - 1;
      const selection = reportSummaryScope === "sessions";
      const overrides = reportSessionTrend?.points;
      const points = [];
      for (let ago = 13; ago >= 0; ago--) {
        const date = new Date(end - ago * 86400000);
        const iso = date.toISOString().slice(0, 10);
        const night = nights.get(iso.replace(/-/g, ""));
        let point = null;
        if (ago === 0) point = value;
        else if (night && !night.active) {
          if (selection && (!overrides || overrides.has(night.id))) {
            const body = overrides?.get(night.id);
            if (body) point = reportMetricValue(metric, body, null);
          } else {
            point = metric.key === "duration"
              ? reportNumber(selection ? night.report_duration_min : night.duration_min)
              : reportNumber(night.means?.[metricIndex]);
          }
        }
        points.push({id: night?.id, date: iso, value: point});
      }
      const reference = points.slice(6, 13).map((point) => point.value).filter((v) => v !== null);
      return {points, count: reference.length,
        mean: reference.length ? reference.reduce((sum, v) => sum + v, 0) / reference.length : null};
    }

    function drawReportTrend(svg, trend, metric, {openNights = false, selectPoint} = {}) {
      svg.replaceChildren();
      const expanded = openNights || !!selectPoint;
      const width = expanded ? Math.max(260, svg.clientWidth || 600) : 48;
      const height = expanded ? 150 : 22;
      const left = expanded ? 50 : 2, right = expanded ? 24 : 2;
      const last = Math.max(1, trend.points.length - 1);
      const spacing = (width - left - right) / last;
      // Allow 40 px for each MM-DD label, staggering rows on narrow night plots.
      const dateRows = openNights ? Math.ceil(40 / spacing) : 1;
      const rowHeight = 18;
      const top = expanded ? 16 : 2, bottom = expanded ? 28 + (dateRows - 1) * rowHeight : 2;
      svg.setAttribute("viewBox", `0 0 ${width} ${height}`);
      const values = trend.points.map((point) => point.value).filter((v) => v !== null);
      if (!values.length) return;
      if (trend.mean !== null) values.push(trend.mean);

      const low = Math.min(...values), high = Math.max(...values);
      const padding = Math.max((high - low) * 0.12, metric.key === "duration" ? 1 : 0.01);
      const y = (v) => top + (high + padding - v) / (high - low + padding * 2) * (height - top - bottom);
      const x = (i) => left + i * spacing;

      if (openNights) {
        const grid = svgNode("g", {class: "report-gridline", "pointer-events": "none", "aria-hidden": "true"});
        trend.points.forEach((_, i) => grid.appendChild(svgNode("line", {
          x1: x(i), x2: x(i), y1: top, y2: height - bottom,
        })));
        const levels = low === high ? [low] : [low, (low + high) / 2, high];
        levels.forEach(v => grid.appendChild(svgNode("line", {
          x1: left, x2: width - right, y1: y(v), y2: y(v),
        })));
        svg.appendChild(grid);
      }

      let path = "", previous = false;
      trend.points.forEach((point, i) => {
        if (point.value === null) { previous = false; return; }
        path += `${previous ? "L" : "M"}${x(i)},${y(point.value)} `;
        previous = true;
      });
      svg.appendChild(svgNode("path", {d: path, fill: "none", stroke: metric.color, "stroke-width": 1.5}));

      if (expanded) {
        [low, high].forEach((v, i) => {
          if (i && high === low) return;
          svg.appendChild(svgText(formatReportMetric(metric, v), left - 7, y(v) + 4, {"text-anchor": "end"}));
        });
        if (trend.mean !== null) svg.appendChild(svgNode("line", {
          x1: left, x2: width - right, y1: y(trend.mean), y2: y(trend.mean),
          stroke: "var(--muted)", "stroke-width": 1, "stroke-dasharray": "3 4",
        }));
        trend.points.forEach((point, i) => {
          if (!openNights && i !== 0 && i !== Math.floor(last / 2) && i !== last) return;
          const labelY = height - 6 - (dateRows - 1 - i % dateRows) * rowHeight;
          const anchor = !openNights && i === 0 ? "start" : !openNights && i === last ? "end" : "middle";
          svg.appendChild(svgText(point.date.slice(5), x(i), labelY, {"text-anchor": anchor}));
        });
      }
      trend.points.forEach((point, i) => {
        if (point.value === null) return;
        const center = {cx: x(i), cy: y(point.value)};
        const dot = svgNode("circle", {...center, r: expanded ? 3 : 1.3, fill: metric.color});
        svg.appendChild(dot);

        let target = dot;
        if (openNights && point.id) {
          target = svgNode("circle", {...center, r: 12, fill: "transparent", role: "link", tabindex: 0});
          target.dataset.action = target.dataset.enterAction = "report.open-night";
          target.dataset.value = point.id;
          svg.appendChild(target);
        }

        const title = svgNode("title", {});
        i18n.text(title, i18n.join([point.date, ": ",
          formatReportMetric(metric, point.value), " ", metric.unit]));
        target.appendChild(title);
      });

      if (expanded) {
        const show = (event) => {
          const rect = svg.getBoundingClientRect();
          const index = Math.max(0, Math.min(last, Math.round(
            ((event.clientX - rect.left) * width / rect.width - left) / (width - left - right) * last)));
          const point = trend.points[index];
          if (selectPoint) selectPoint(point);
          else AirCANnect.ui.text("reportHistoryValue", i18n.join([
            point.date, " · ", formatReportMetric(metric, point.value), " ", metric.unit,
          ]));
        };
        svg.onpointermove = show;
        svg.onpointerdown = show;
      }
    }

    function reportAhiPie(result) {
      const svg = svgNode("svg", {viewBox: "0 0 32 32", class: "report-ahi-pie", role: "img"});
      const available = result && result.events_available && !(result.missing_event_mask & 1);
      const parts = reportEventCountFields.slice(0, 4).map((item) => ({...item,
        value: available ? Number(result[item.field] || 0) : 0,
        color: reportEventDefs.find((def) => def.key === item.key).color}));
      const total = parts.reduce((sum, part) => sum + part.value, 0);
      const label = !available ? i18n.message("report.events_unavailable") : total === 0 ? i18n.message("report.no_apneas") :
        parts.map((part) => part.key + " " + part.value).join(", ");
      i18n.text(svg, label, "aria-label");
      const title = svgNode("title", {});
      i18n.text(title, label);
      svg.appendChild(title);

      if (!total) {
        svg.appendChild(svgNode("circle", {cx: 16, cy: 16, r: 13, fill: "var(--line)"}));
        return svg;
      }

      let angle = -Math.PI / 2;
      parts.forEach((part) => {
        if (!part.value) return;
        const next = angle + part.value / total * Math.PI * 2;
        svg.appendChild(part.value === total
          ? svgNode("circle", {cx: 16, cy: 16, r: 13, fill: part.color})
          : svgNode("path", {d: `M16 16 L${16 + 13 * Math.cos(angle)} ${16 + 13 * Math.sin(angle)} A13 13 0 ${part.value / total > .5 ? 1 : 0} 1 ${16 + 13 * Math.cos(next)} ${16 + 13 * Math.sin(next)} Z`, fill: part.color}));
        angle = next;
      });
      return svg;
    }

    function renderReportTiles(result, selected, period = false) {
      const container = document.getElementById("reportMetricTiles");
      if (!container) return;
      container.replaceChildren();
      reportMetricTiles.forEach((metric) => {
        const value = period && metric.key === "duration"
          ? result?.nights ? result.duration_min / result.nights : null
          : reportMetricValue(metric, result, reportSummaryScope === "sessions" ? null : selected);
        const trend = reportTrend(metric, selected, value);
        const button = document.createElement(period ? "div" : "button");
        button.type = "button";
        button.className = "report-metric";
        button.dataset.action = "report.metric";
        button.dataset.value = metric.key;
        button.style.setProperty("--metric-color", metric.color);
        button.setAttribute("aria-expanded", String(reportHistoryMetric === metric.key));
        button.setAttribute("aria-controls", "reportMetricHistory");
        const comparison = i18n.message("report.metric_comparison", {
          label: metric.label, value: formatReportMetric(metric, trend.mean),
          unit: metric.unit, count: trend.count,
        });
        i18n.text(button, !period && reportSummaryScope === "sessions"
          ? i18n.join([i18n.message("report.selected_calculated"), comparison], "; ")
          : comparison, "title");
        if (period) {
          delete button.dataset.action;
          delete button.dataset.value;
          button.removeAttribute("aria-expanded");
          button.removeAttribute("aria-controls");
          const coverage = metric.key === "duration" ? result?.nights
            : metric.key === "ahi" ? result?.ahi_nights : result?.statistics?.[metric.key]?.nights;
          i18n.text(button, i18n.message("report.coverage", {
              count: coverage || 0, days: reportPeriodDays,
            }), "title");
        }

        button.innerHTML = '<span class="report-metric-label"></span><span class="report-metric-main">' +
          '<span class="report-metric-value"></span></span><span class="report-metric-footer">' +
          '<span class="report-metric-unit"></span><span class="report-metric-delta"></span></span>';
        i18n.text(button.querySelector(".report-metric-label"), metric.label);
        i18n.text(button.querySelector(".report-metric-value"), formatReportMetric(metric, value));
        i18n.text(button.querySelector(".report-metric-unit"), metric.unit);
        i18n.text(button.querySelector(".report-metric-delta"), formatReportMetric(metric,
          value === null || trend.mean === null ? null : value - trend.mean, true));
        if (period) {
          i18n.text(button.querySelector(".report-metric-delta"), "");
          if (metric.key === "duration") {
            i18n.text(button.querySelector(".report-metric-label"), i18n.message("report.therapy_mean"));
            i18n.text(button.querySelector(".report-metric-unit"), result?.nights
              ? i18n.message("report.total_duration", {
                duration: fmtMinutes(Math.round(result.duration_min)),
              }) : "--");
          }
        }

        if (metric.key === "ahi") button.querySelector(".report-metric-main").appendChild(reportAhiPie(result));
        else if (!period) {
          const spark = svgNode("svg", {class: "report-spark", "aria-hidden": "true"});
          (metric.key === "duration" ? button.querySelector(".report-metric-unit") :
            button.querySelector(".report-metric-main")).appendChild(spark);
          drawReportTrend(spark, trend, metric);
        }
        container.appendChild(button);
      });
      if (!period) renderReportHistory();
    }

    function renderReportHistory() {
      const panel = document.getElementById("reportMetricHistory");
      if (!panel) return;
      document.querySelectorAll('#reportMetricTiles [data-value]').forEach((button) => {
        button.setAttribute("aria-expanded", String(button.dataset.value === reportHistoryMetric));
      });
      const metric = reportMetricTiles.find((item) => item.key === reportHistoryMetric);
      panel.hidden = !metric || reportViewMode === "period" || showingOnlyOximetry();
      if (panel.hidden) return;

      const selected = selectedReportNight();
      const selection = reportSummaryScope === "sessions";
      const trend = reportTrend(metric, selected, reportMetricValue(metric,
        selection ? reportSelectionResult : reportResult, selection ? null : selected));
      AirCANnect.ui.text("reportHistoryTitle", i18n.join([metric.label, metric.unit,
        i18n.message("report.comparison_nights", {count: trend.count}),
      ].filter(Boolean), " · "));
      AirCANnect.ui.text("reportHistoryValue", i18n.message("report.previous_days", {
        value: formatReportMetric(metric, trend.mean),
      }));

      const plot = document.getElementById("reportHistoryPlot");
      i18n.text(plot, i18n.join([metric.label, ": ", i18n.join(trend.points.map(
        (p) => i18n.join([p.date, " ", formatReportMetric(metric, p.value)])), ", "),
      ]), "aria-label");
      drawReportTrend(plot, trend, metric, {openNights: true});
    }

    function renderReportStatistics(result, period = false) {
      const body = document.getElementById("reportStatisticsBody");
      if (!body) return;
      body.replaceChildren();
      const stats = reportStatistics(result);
      if (!period && oximetryView.source) {
        for (const key of oximetryChannels) delete stats[key];
        refreshSourceStatistics(oximetryView);
        Object.assign(stats, oximetryView.stats);
      }
      const rows = [["pressure", "Pressure (IPAP)", "cmH2O", 1], ["epap", "EPAP", "cmH2O", 1],
        ["leak", "Leak", "L/min", 1], ["flow_limitation", "Flow limitation", "", 1],
        ["snore", "Snore", "", 1], ["respiratory_rate", "Resp. rate", "/min", 1],
        ["tidal_volume", "Tidal volume", "mL", 1000], ["minute_ventilation", "Minute vent.", "L/min", 1],
        ["target_ventilation", "Target vent.", "L/min", 1],
        ["inspiration_time", "Insp. time", "s", 1], ["expiration_time", "Exp. time", "s", 1],
        ["ie_ratio", "I:E", "", 0.01],
        ["spo2", "SpO2", "%", 1], ["pulse", "Pulse", "bpm", 1],
        ["pi", "PI", "%", 1], ["movement", i18n.message("report.movement"), "", 1]];
      rows.forEach(([key, label, unit, scale]) => {
        if (!period && showingOnlyOximetry() && !oximetryChannels.includes(key)) return;
        if (oximetryChannels.includes(key) &&
            (!stats[key] || (period && !stats[key].nights))) return;
        const row = body.insertRow();
        const cell = row.insertCell();
        i18n.text(cell, label);
        const small = document.createElement("small");
        i18n.text(small, unit);
        cell.appendChild(small);

        ["min", "mean", "median", "p95", "max"].forEach((field) => {
          const value = reportNumber(stats[key] && stats[key][field]);
          i18n.text(row.insertCell(), value === null ? "--"
            : i18n.join([i18n.numberMessage(value * scale,
              scale === 1000 ? 0 : 2, scale === 1000 ? 0 : 2),
              key === "ie_ratio" ? ":1" : ""]));
        });
        if (period) i18n.text(row.insertCell(), (stats[key]?.nights || 0) + "/" + reportPeriodDays);
      });

      const leak = result && result.leak_duration;
      const footer = document.getElementById("reportLeakDuration");
      if (footer) {
        footer.hidden = !leak || !leak.recorded_ms;
        if (!footer.hidden) {
          const seconds = Math.floor(leak.above_ms / 1000);
          i18n.text(footer, i18n.join(["Leak > ", leak.threshold, " L/min: ",
            Math.floor(seconds / 3600), "h ", Math.floor(seconds % 3600 / 60), "m ",
            seconds % 60, "s (", i18n.numberMessage(
              100 * leak.above_ms / leak.recorded_ms, 2, 2), "%)"]));
          i18n.text(footer, i18n.message("report.leak_percentage"), "title");
        }
      }
    }

    function renderReportSettings(result) {
      const body = document.getElementById("reportSettingsBody");
      if (!body) return;
      body.replaceChildren();
      const values = result && result.settings || [];
      const modes = ["CPAP", "AutoSet", "AutoSet for Her", "S", "ST", "T", "VAuto", "ASV", "ASVAuto", "iVAPS", "PAC"];
      const mode = reportNumber(values[0]);
      const needsRefresh = result && result.settings_need_refresh;
      AirCANnect.ui.text("reportSettingsMode", needsRefresh ? i18n.message("report.needs_refresh")
        : mode === null ? i18n.message("status.unavailable") : modes[mode] ||
          i18n.message("report.unknown_mode", {mode}));
      AirCANnect.ui.text("reportSettingsSource", needsRefresh
        ? i18n.message("report.settings_refresh")
        : mode === null ? i18n.message("report.settings_unavailable")
        : "");

      const labels = [i18n.message("report.mode"), "Pressure", i18n.message("report.min_pressure"), i18n.message("report.max_pressure"), "IPAP", "EPAP",
        "Max IPAP", "Min EPAP", "Max EPAP", "PS", "Min PS", "Max PS", "Ti min", "Ti max",
        "Ti", "Resp. rate", i18n.message("report.start_pressure"), "EPR", i18n.message("report.epr_level"), i18n.message("report.epr_mode"), i18n.message("report.ramp"), i18n.message("report.ramp_time"), i18n.message("report.humidity")];
      values.forEach((value, i) => {
        if (reportNumber(value) === null || mode === null) return;
        if ((i === 18 || i === 19) && values[17] === 0) return;
        if (i === 21 && values[20] !== 1) return;

        let text = String(value);
        if (i === 0) text = modes[value] || text;
        else if ((i >= 1 && i <= 11) || i === 16 || i === 18) text = i18n.join([i18n.numberMessage(value, 1, 1), " cmH2O"]);
        else if (i >= 12 && i <= 14) text = i18n.join([i18n.numberMessage(value, 2, 2), " s"]);
        else if (i === 15) text += " /min";
        else if (i === 17) text = [i18n.message("ui.off"), i18n.message("ui.on")][value] || text;
        else if (i === 19) text = [i18n.message("report.ramp_only"), i18n.message("report.full_time")][value] || text;
        else if (i === 20) text = [i18n.message("ui.off"), i18n.message("report.timed"), i18n.message("report.auto")][value] || text;
        else if (i === 21) text += " min";

        const row = body.insertRow();
        i18n.text(row.insertCell(), labels[i]);
        i18n.text(row.insertCell(), text);
      });
    }

    function renderOptionalReportMetric(cardId, valueId, visible, value) {
      const card = document.getElementById(cardId);
      if (card) card.hidden = !visible;
      AirCANnect.ui.text(valueId, visible ? value : "--");
    }

    function reportDayOffset(day, offset) {
      if (!/^\d{8}$/.test(day)) return "";
      return new Date(Date.UTC(+day.slice(0, 4), +day.slice(4, 6) - 1,
        +day.slice(6, 8) + offset)).toISOString().slice(0, 10).replace(/-/g, "");
    }

    function reportPeriodFirst() {
      return reportDayOffset(reportPeriodEnd, 1 - reportPeriodDays);
    }

    function reportDayLabel(day) {
      return day ? day.slice(0, 4) + "-" + day.slice(4, 6) + "-" + day.slice(6, 8) : "--";
    }

    function canSelectReportSessions(night) {
      return !!(night?.sessions?.length || night?.has_sessions || night?.oximetryOnly) && !night.active;
    }

    function renderReportViewMode(night) {
      const period = reportViewMode === "period";
      const oximetryOnly = !period && (showingOnlyOximetry() || night?.oximetryOnly);
      document.getElementById("reportOximetryPartial").hidden = period || !night?.oximetry_partial;
      const picker = document.getElementById("reportOximetryPicker");
      if (picker) {
        const pending = !period && night && !oximetryView.night && nightOximetryFiles(night).length > 0;
        picker.hidden = period || (!pending && !oximetryView.options.length);
        picker.style.visibility = pending ? "hidden" : "";
      }
      for (const id of ["reportNightActions", "reportZoomTools", "reportCharts"]) {
        const element = document.getElementById(id);
        if (element) element.hidden = period;
      }
      document.getElementById("reportTherapySettings").hidden = period || oximetryOnly;
      document.getElementById("reportSessions").hidden = period;
      document.getElementById("reportMetricTiles").hidden = oximetryOnly;
      document.querySelector(".report-event-strip").hidden = oximetryOnly;
      document.querySelector(".report-stat-strip").hidden = oximetryOnly;
      for (const id of ["reportPeriodActions", "reportPeriodTrends", "reportPeriodNightsHeading"]) {
        const element = document.getElementById(id);
        if (element) element.hidden = !period;
      }
      document.querySelectorAll('[data-action="report.view"]').forEach((button) =>
        button.setAttribute("aria-pressed", String(button.dataset.value === reportViewMode)));
      AirCANnect.ui.text("reportSummaryCaption", period ? i18n.message("report.period_summary") : i18n.message("ui.night.summary"));
      AirCANnect.ui.text("reportStatisticsScope", period ? i18n.message("report.full_period") : i18n.message("ui.full.night"));
      const scope = document.getElementById("reportSummaryScope");
      if (scope) scope.hidden = period;
      document.querySelectorAll('[data-action="report.scope"]').forEach((button) => {
        button.setAttribute("aria-pressed", String(button.dataset.value === reportSummaryScope));
        button.disabled = !reportResult || (button.dataset.value === "sessions" && !canSelectReportSessions(reportResult));
      });
      if (!period && reportSummaryScope === "sessions") {
        AirCANnect.ui.text("reportSummaryCaption", i18n.message("ui.selected.sessions"));
        AirCANnect.ui.text("reportStatisticsScope", i18n.message("ui.selected.sessions"));
      }
      if (period) {
        const history = document.getElementById("reportMetricHistory");
        if (history) history.hidden = true;
        const oxygen = document.getElementById("reportSpo2Metric");
        if (oxygen) oxygen.hidden = true;
      }
    }

    function renderReportPeriod() {
      if (!reportPeriodEnd) reportPeriodEnd = selectedReportNight()?.id || "";
      const data = reportPeriodResult;
      document.querySelectorAll('[data-action="report.period-days"]').forEach((button) =>
        button.setAttribute("aria-pressed", String(Number(button.dataset.value) === reportPeriodDays)));
      AirCANnect.ui.text("reportPeriodRange", reportDayLabel(reportPeriodFirst()) + " – " + reportDayLabel(reportPeriodEnd));
      const next = document.getElementById("reportPeriodNext");
      if (next) next.disabled = !reportPeriodEnd || reportPeriodEnd >= (reportSummary?.latest_cpap || "");
      AirCANnect.ui.text("reportPeriodCoverage", data ? i18n.message("report.coverage", {
        count: data.nights, days: data.days,
      }) : "");

      const result = data ? {...data, events_available: data.event_nights > 0,
        ca_count: data.events[0], oa_count: data.events[1], ua_count: data.events[2],
        hypopnea_count: data.events[3], arousal_count: data.events[4]} : null;
      renderReportTiles(result, null, true);
      renderReportStatistics(result, true);
      renderReportEventCounts(result);
      const events = document.getElementById("reportEventCounts");
      if (events) i18n.text(events, i18n.message("report.event_coverage", {
        count: data?.event_nights || 0, days: reportPeriodDays,
      }), "title");
      AirCANnect.ui.text("reportRdi", reportNumber(data?.rdi) === null ? "--" : i18n.numberMessage(data.rdi, 2, 2));
      AirCANnect.ui.text("reportCsr", formatReportMetric(reportMetricTiles[0], reportNumber(data?.csr_minutes)));
      renderReportPeriodCharts();
    }

    function renderReportPeriodCharts() {
      const container = document.getElementById("reportPeriodCharts");
      if (!container || reportViewMode !== "period") return;
      container.replaceChildren();
      AirCANnect.ui.text("reportPeriodReadout", "");
      const daily = reportPeriodResult?.nights_daily || [];
      if (!daily.length) return;
      reportMetricTiles.slice(0, 4).forEach((metric, index) => {
        const section = document.createElement("div");
        section.className = "report-period-chart";
        const heading = document.createElement("h4");
        i18n.text(heading, i18n.join([metric.label, metric.unit].filter(Boolean), " · "));
        section.appendChild(heading);
        const svg = svgNode("svg", {role: "img", "aria-label":
          i18n.message("report.metric_by_night", {label: metric.label})});
        section.appendChild(svg);
        container.appendChild(section);
        const points = daily.map((night) => ({id: night.id, date: reportDayLabel(night.id),
          value: reportNumber(index === 0 ? night.duration_min : night.means[index - 1])}));
        const selectPoint = (point) => {
          const readout = document.getElementById("reportPeriodReadout");
          if (!readout) return;
          const caption = document.createElement("span");
          i18n.text(caption, i18n.join([point.date, " · ", metric.label, ": ",
            formatReportMetric(metric, point.value), " ", metric.unit]));
          readout.replaceChildren(caption);
          if (point.value === null) return;
          const button = document.createElement("button");
          button.className = "btn";
          i18n.text(button, i18n.message("report.open_night"));
          button.dataset.action = "report.open-night";
          button.dataset.value = point.id;
          readout.appendChild(button);
        };
        drawReportTrend(svg, {points, mean: null}, metric, {selectPoint});
      });
    }

    function cancelReportPeriodRequest() {
      if (reportPeriodController) reportPeriodController.abort();
      reportPeriodController = null;
      reportPeriodReload = false;
      reportPeriodWaiting = null;
    }

    function reportSelectionRequest(id, result, hidden) {
      const indices = result.sessions.flatMap((s, i) => hidden.has(Number(s.start)) ? [] : [i]).join(",");
      const version = result.generation + "." + result.source_revision;
      return {key: "sessions:v1:" + id + ":" + version + ":" + indices,
        url: "/api/report/summary?night=" + id + "&sessions=" + indices + "&v=" + version};
    }

    async function reportAggregateBody(response, key, saved, signal) {
      if (response.status === 304 && saved) return saved.body;
      if (response.status !== 200) {
        throw i18n.failure(AirCANnect.http.responseError(await response.text(), response.status));
      }
      const body = await response.json();
      if (!signal.aborted) void writeReportCache([{key, value: {
        body, etag: response.headers.get("ETag") || ""}, bytes: JSON.stringify(body).length * 2}]);
      return body;
    }

    async function historicalReportPoint(night, prefs, signal) {
      const response = await pollSignalStoreNight(reportLoadToken, night.id, signal, night);
      const result = response?.result;
      if (!result || result.active || signal.aborted) return null;
      if (prefs.scope !== "sessions" || !result.sessions.length) return result;

      const hidden = effectiveHiddenSessions(result.sessions, prefs.hidden, prefs.oxi.size > 0);
      if (hidden.size === result.sessions.length) return null;
      const {key, url} = reportSelectionRequest(night.id, result, hidden);
      const saved = (await readReportCache([key])).get(key);
      if (saved) return saved.body;
      return pollReportFetch({
        active: () => !signal.aborted, maxAttempts: REPORT_RESULT_POLL_MAX_ATTEMPTS,
        request: () => AirCANnect.http.request(url, conditionalRequestOptions(null, signal)).catch(() => null),
        handle: async reply => reply?.status === 202 ? {waitForReport: true}
          : {done: true, value: reply && await reportAggregateBody(reply, key, null, signal)},
      });
    }

    function updateSessionTrend(selected) {
      const id = selected?.id;
      if (reportSessionTrend?.id === id && reportSessionTrend?.index === reportSummary) return;
      reportSessionTrend?.controller.abort();
      reportSessionTrend = null;
      if (!id) return;

      const points = new Map();
      const controller = new AbortController();
      reportSessionTrend = {id, index: reportSummary, points, controller};
      const first = reportDayOffset(id, -13);
      const jobs = [];
      for (const night of reportTrendByDay.values()) {
        if (night.id < first || night.id >= id || night.active) continue;
        const prefs = reportSessionPreferences(night.id);
        if (prefs.scope === "night" && night.report_duration_min != null) continue;
        points.set(night.id, null);
        // Do not trigger a background rebuild of an unopened, unpublished night.
        if (night.materialized === false && !night.report_revision) continue;
        jobs.push(async () => {
          if (controller.signal.aborted) return;
          try {
            points.set(night.id, await historicalReportPoint(night, prefs, controller.signal));
          } catch (_) { /* Unavailable historical metrics remain gaps. */ }
        });
      }
      if (jobs.length) void runReportFetchJobs(jobs, 1).then(() => {
        if (!controller.signal.aborted) renderReportSummary();
      });
    }

    async function loadReportPeriod(retryFailed = false) {
      const selection = reportViewMode === "night" && reportSummaryScope === "sessions";
      if (reportViewMode !== "period" && !selection) return;
      if (selection && (!reportResult || showingOnlyOximetry())) return;
      if (reportPeriodController) { reportPeriodReload = true; return; }
      if (!reportPeriodEnd) reportPeriodEnd = selectedReportNight()?.id || "";
      if (!reportPeriodEnd) return;

      const controller = new AbortController();
      reportPeriodController = controller;
      reportPeriodWaiting = null;
      const current = () => reportPeriodController === controller && !controller.signal.aborted;
      const {key, url} = selection ? reportSelectionRequest(reportCurrentNightId, reportResult, reportHiddenSessions)
        : {key: "period:v3:" + reportPeriodEnd + ":" + reportPeriodDays,
          url: "/api/report/summary?night=" + reportPeriodEnd + "&days=" + reportPeriodDays};
      let saved = null;
      AirCANnect.ui.message("reportMsg", selection ? i18n.message("report.loading_sessions") : i18n.message("report.loading_period"), true, true);
      try {
        saved = (await readReportCache([key])).get(key);
        if (!current()) return;
        if (selection && saved && !reportSelectionResult) {
          reportSelectionResult = saved.body;
          renderReportSummary();
        }

        const options = conditionalRequestOptions(saved, controller.signal);
        if (retryFailed) options.headers["X-Report-Retry"] = "1";
        const revision = reportBuildRevision();
        const response = await AirCANnect.http.request(url, options);
        if (!current()) return;
        if (response.status === 202) {
          reportPeriodWaiting = revision;
          if (revision !== reportBuildRevision()) reportPeriodReload = true;
          AirCANnect.ui.message("reportMsg", selection ? i18n.message("report.preparing_sessions") : i18n.message("report.preparing_period"), true, true);
          return;
        }
        const body = await reportAggregateBody(response, key, saved, controller.signal);
        if (!current()) return;
        if (selection) reportSelectionResult = body;
        else reportPeriodResult = body;
        renderReportSummary();
        const notes = [];
        if (body.active_nights) notes.push(i18n.message("report.active_excluded", {count: body.active_nights}));
        if (body.outdated_nights) notes.push(i18n.message("report.outdated_count", {count: body.outdated_nights}));
        if (body.checkpoint_missing) notes.push(i18n.message("report.distributions_missing", {count: body.checkpoint_missing}));
        if (body.layout_blocked) notes.push(i18n.message("report.layout_blocked", {count: body.layout_blocked}));
        AirCANnect.ui.message("reportMsg", notes.length ? i18n.join(notes, "; ") :
          (selection ? i18n.message("report.sessions_loaded") : i18n.message("report.period_loaded")), true, !!notes.length);
      } catch (error) {
        if (!current()) return;
        if (saved) {
          if (selection) reportSelectionResult = saved.body;
          else reportPeriodResult = saved.body;
          renderReportSummary();
        }
        AirCANnect.ui.message("reportMsg", saved ? i18n.message("report.offline_error", {
          error: i18n.error(error),
        }) : i18n.error(error), false, true);
      } finally {
        if (current()) {
          reportPeriodController = null;
          if (reportPeriodReload) { reportPeriodReload = false; loadReportPeriod(); }
        }
      }
    }

    function renderReportSummary() {
      if (reportViewMode === "period") {
        updateSessionTrend(null);
        renderReportViewMode();
        renderReportPeriod();
        return;
      }
      const selected = selectedReportNight();

      applyReportSessionPreferences(
        reportResult ? reportCurrentNightId : reportNightLoadKey(selected), reportResult || selected);
      renderReportViewMode(selected);

      const dateBtn = document.getElementById("reportDateBtn");
      if (dateBtn) {
        if (selected) {
          i18n.text(dateBtn, selected.active ? i18n.message("report.recording_date", {
            date: reportDayLabel(selected.id),
          }) : reportDayLabel(selected.id));
        } else {
          i18n.text(dateBtn, i18n.message("report.no_nights"));
        }
      }
      const prevBtn = document.getElementById("reportPrevNight");
      const nextBtn = document.getElementById("reportNextNight");
      const latestBtn = document.getElementById("reportLatestNight");
      if (prevBtn) prevBtn.disabled = !reportSummary?.older;
      if (nextBtn) nextBtn.disabled = !reportSummary?.newer;
      if (latestBtn) latestBtn.disabled = !reportSummary?.newer;
      const pop = document.getElementById("reportCalPop");
      if (pop && pop.classList.contains("open")) renderReportCalendar();
      const displayable = reportResult &&
        (reportResult.state === "ready" || reportResult.state === "partial");
      const selection = reportSummaryScope === "sessions";
      updateSessionTrend(selection && reportSelectionResult ? selected : null);
      const data = selection ? reportSelectionResult : displayable ? reportResult : null;
      const statistics = selection && data ? {...data, events_available: data.event_nights > 0,
        ca_count: data.events[0], oa_count: data.events[1], ua_count: data.events[2],
        hypopnea_count: data.events[3], arousal_count: data.events[4]} : data;
      AirCANnect.ui.text("reportRdi", reportNumber(data?.rdi) !== null ? i18n.numberMessage(Number(data.rdi), 2, 2) : "--");
      renderReportTiles(statistics, selected);
      renderReportStatistics(statistics);
      renderReportSettings(displayable ? reportResult : null);

      const spo2Median = displayable &&
        reportNumber(reportResult.spo2_median) !== null ?
        Number(reportResult.spo2_median).toFixed(0) + "%" : "--";
      const spo2Threshold = displayable &&
        reportNumber(reportResult.spo2_threshold_minutes) !== null ?
        Math.round(Number(reportResult.spo2_threshold_minutes)) + "m" : "--";
      const spo2Visible = !oximetryView.source && !selection && (spo2Median !== "--" || spo2Threshold !== "--");
      renderOptionalReportMetric(
        "reportSpo2Metric",
        "reportSpo2Summary",
        spo2Visible,
        spo2Median + " / " + spo2Threshold);

      const csrVisible = reportNumber(data?.csr_minutes) !== null;
      AirCANnect.ui.text("reportCsr", csrVisible ? Math.round(Number(data.csr_minutes)) + "m" : "--");

      renderReportEventCounts(statistics);
      renderReportSessions((reportResult || selected)?.sessions || []);
      updateReportZoomControls();
    }

    // Conditional GET by stable night id. Poll while the backend is building.
    function isTransientReportError(text) {
      try {
        const parsed = JSON.parse(text);
        const code = parsed && parsed.error ? parsed.error : "";
        return code === "report_queue_busy" ||
               code === "report_queue_unavailable" ||
               code === "report_stream_unavailable" ||
               code === "report_stream_slots_full" ||
               code === "stream_busy" ||
               code === "stream_slots_full" ||
               code === "response_alloc";
      } catch (error) {
        return false;
      }
    }

    function cancelReportLoadRequest() {
      reportNightWaiting = null;
      if (!reportLoadAbortController) return;
      reportLoadAbortController.abort();
      reportLoadAbortController = null;
    }

    function cancelReportRangeRequest() {
      if (!reportRangeAbortController) return;
      reportRangeAbortController.abort();
      reportRangeAbortController = null;
    }

    function watchReportBlock(flight, signal) {
      if (flight.owners.has(signal)) return;
      const release = () => {
        flight.owners.delete(signal);
        if (!flight.owners.size) flight.controller.abort();
      };
      flight.owners.set(signal, release);
      signal.addEventListener("abort", release, {once:true});
    }

    function shareReportBlock(url, owner, needed, read) {
      owner.throwIfAborted();
      let flight = reportPendingBlocks.get(url);
      if (!flight || flight.controller.signal.aborted) {
        flight = {controller:new AbortController(), owners:new Map(), needed};
        reportPendingBlocks.set(url, flight);
        flight.promise = read(flight.controller.signal).finally(() => {
          for (const [signal, release] of flight.owners)
            signal.removeEventListener("abort", release);
          if (reportPendingBlocks.get(url) === flight) reportPendingBlocks.delete(url);
        });
      } else if (owner === reportRangeAbortController?.signal) {
        // A statistics read may have opened this same oximetry chunk first.
        flight.needed = needed;
      }
      watchReportBlock(flight, owner);
      return flight.promise;
    }

    function abortReportBlockRequests() {
      for (const flight of reportPendingBlocks.values()) flight.controller.abort();
      reportPendingBlocks.clear();
    }

    function replaceReportRangeRequest(range) {
      const previous = reportRangeAbortController;
      reportRangeAbortController = new AbortController();
      if (!previous) return;

      // Claim shared transfers before releasing the old range, including its prefetch.
      if (reportPendingBlocks.size) {
        const tracks = signalStoreExpandedChartKeys().flatMap(key =>
          signalStoreChartParts(reportChartDefinition(key)).flatMap(name => reportSignalTracks(name)));
        for (const flight of reportPendingBlocks.values()) {
          if (flight.owners.has(previous.signal) && flight.needed(tracks, range.from, range.to))
            watchReportBlock(flight, reportRangeAbortController.signal);
        }
      }
      previous.abort();
    }

    function cancelReportRequests(preserveRange = false) {
      updateSessionTrend(null);
      cancelReportPeriodRequest();
      reportFinishDrag(true, false);
      cancelReportLoadRequest();
      cancelReportRangeRequest();
      reportLoadToken++;
      reportRangeToken++;
      if (!preserveRange) reportRangeView = null;
    }

    function reportBuildRevision(data = AirCANnect.snapshots.read("report").data) {
      return Number(data?.serial) || 0;
    }

    async function pollReportFetch(options) {
      const active = options.active || (() => true);
      const delay = options.delayMs || REPORT_POLL_DELAY_MS;
      const maxAttempts = options.maxAttempts || 1;
      const deadline = Date.now() + maxAttempts * delay;
      for (let attempt = 0; attempt < maxAttempts; attempt++) {
        if (!active()) return null;
        const reportSnapshot = AirCANnect.snapshots.read("report");
        let response;
        try {
          response = await options.request();
        } catch (error) {
          if (error && error.name === "AbortError") return null;
          await AirCANnect.time.delay(delay);
          continue;
        }
        if (!active()) return null;
        const action = await options.handle(response);
        if (!action) return null;
        if (action.done) return action.value;
        const remainingMs = deadline - Date.now();
        if (remainingMs <= 0) break;

        if (action.waitForReport) {
          await AirCANnect.snapshots.wait("report",
            (data) => reportBuildRevision(data) !== reportBuildRevision(reportSnapshot.data),
            reportSnapshot.serial,
            Math.min(REPORT_SSE_FALLBACK_MS, remainingMs));
        } else {
          await AirCANnect.time.delay(
            Math.min(
              action.delayMs == null ? delay : action.delayMs,
              remainingMs));
        }
      }
      return options.timeoutValue === undefined ? null : options.timeoutValue;
    }

    async function pollReportPlot(url, signal, active, decode) {
      let lastError;
      const result = await pollReportFetch({
        active,
        maxAttempts: REPORT_SIGNAL_POLL_MAX_ATTEMPTS,
        delayMs: REPORT_POLL_DELAY_MS,
        request: async () => {
          try { return await AirCANnect.http.requestBody(url, {signal}); }
          catch (error) { lastError = error; throw error; }
        },
        handle: reply => {
          lastError = null;
          if (reply.response.status === 202) return {done: false, waitForReport: true};
          if (reply.response.status === 503) {
            const text = new TextDecoder().decode(reply.body);
            if (isTransientReportError(text)) {
              lastError = i18n.failure(reportFailureMessage(text));
              return {done: false};
            }
          }
          return decode(reply);
        },
      });
      if (!result && active() && lastError) throw lastError;
      return result;
    }

    function conditionalRequestOptions(cached, signal) {
      const headers = {};
      if (cached && cached.etag) headers["If-None-Match"] = cached.etag;
      return {cache: "no-cache", headers, signal};
    }

    function reportArtifactRevision(response) {
      return String(
        response.headers.get("X-Report-Source-Revision") || "").toLowerCase();
    }

    async function runReportFetchJobs(jobs, concurrency) {
      if (!jobs.length) return;

      let next = 0;
      let firstError = null;
      const workers = [];
      const workerCount = Math.min(concurrency || 2, jobs.length);
      for (let i = 0; i < workerCount; i++) {
        workers.push((async () => {
          while (next < jobs.length) {
            const job = jobs[next++];
            try {
              await job();
            } catch (error) {
              if (!firstError) firstError = error;
            }
          }
        })());
      }
      await Promise.all(workers);
      if (firstError) throw firstError;
    }

    function reportChartDefinition(key) {
      return reportChartDefs.find((definition) => definition.key === key) ||
        null;
    }

    function reportRangeWindow(lo, hi) {
      return Number.isFinite(lo) && Number.isFinite(hi) && hi > lo
        ? {from: lo, to: hi} : null;
    }

    function signalStoreMagic(bytes, expected) {
      if (bytes.length < expected.length) return false;
      for (let i = 0; i < expected.length; i++) {
        if (bytes[i] !== expected.charCodeAt(i)) return false;
      }
      return true;
    }

    function signalStoreMetricSource(valid, str, summary, index) {
      const bit = 1 << index;
      if (!(valid & bit)) return "";
      if (str & bit) return "str_edf";
      if (summary & bit) return "summary";
      return "calculated";
    }

    function signalStorePopcount(value) {
      let bits = Number(value) >>> 0;
      let count = 0;
      while (bits) {
        bits &= bits - 1;
        count++;
      }
      return count;
    }

    function decodeSignalStoreNight(buffer) {
      const invalid = {valid: false};
      const bytes = new Uint8Array(buffer);
      const view = new DataView(buffer);
      if (buffer.byteLength < 224 ||
          !signalStoreMagic(bytes, "ACRNIG01") ||
          view.getUint32(12, true) !== buffer.byteLength) {
        return invalid;
      }

      const version = view.getUint16(8, true);
      const headerBytes = view.getUint16(10, true);
      if (!((version === 2 && headerBytes === 224) ||
            (version === 3 && headerBytes === 232) ||
            (version === 4 && headerBytes === 520) ||
            ((version === 5 || version === 6) && headerBytes === 888)) ||
          buffer.byteLength < headerBytes) {
        return invalid;
      }

      const generation = view.getUint32(20, true);
      const revisionValue = view.getBigUint64(24, true);
      const dayStart = Number(view.getBigInt64(32, true));
      const dayEnd = Number(view.getBigInt64(40, true));
      const sessionCount = view.getUint16(64, true);
      const trackCount = view.getUint16(66, true);
      const expectedSize = headerBytes +
        sessionCount * SIGNAL_STORE_SESSION_BYTES +
        trackCount * SIGNAL_STORE_TRACK_BYTES;
      if (!generation || revisionValue === 0n || !(dayEnd > dayStart) ||
          expectedSize !== buffer.byteLength) {
        return invalid;
      }

      const sessions = [];
      let sessionOffset = headerBytes;
      let previousEnd = 0;
      let durationMs = 0;
      for (let i = 0; i < sessionCount; i++) {
        const start = Number(view.getBigInt64(sessionOffset, true));
        const end = Number(view.getBigInt64(sessionOffset + 8, true));
        if (!(end > start) || start < dayStart || end > dayEnd ||
            (i && start < previousEnd)) {
          return invalid;
        }
        sessions.push({
          start,
          end,
          duration_min: Math.round((end - start) / 60000),
        });
        durationMs += end - start;
        previousEnd = end;
        sessionOffset += SIGNAL_STORE_SESSION_BYTES;
      }
      if (BigInt(Math.round(durationMs)) !== view.getBigUint64(48, true)) {
        return invalid;
      }

      const tracks = [];
      const tracksByName = {};
      let availableSignals = 0;
      for (let index = 0; index < trackCount; index++) {
        const offset = sessionOffset + index * SIGNAL_STORE_TRACK_BYTES;
        const signal = view.getUint8(offset);
        const name = SIGNAL_STORE_SIGNAL_NAMES[signal] || "";
        const interval = view.getUint32(offset + 12, true);
        const phase = view.getUint32(offset + 20, true);
        const blockSlots = view.getUint16(offset + 6, true);
        const firstBlock = Number(view.getBigInt64(offset + 24, true));
        if (!name || view.getUint8(offset + 1) !== 1 || !interval ||
            SIGNAL_STORE_BLOCK_MS % interval !== 0 || phase >= interval ||
            !blockSlots || blockSlots > SIGNAL_STORE_MAX_BLOCKS ||
            firstBlock % SIGNAL_STORE_BLOCK_MS !== 0) {
          return invalid;
        }

        const presentBlocks = bytes.slice(
          offset + 64, offset + 64 + SIGNAL_STORE_BITMAP_BYTES);
        const track = {
          metadataIndex: index,
          signal,
          name,
          unit: view.getUint8(offset + 2),
          lodMask: view.getUint8(offset + 3),
          trackIndex: view.getUint16(offset + 4, true),
          blockSlots,
          presentCount: view.getUint16(offset + 8, true),
          interval,
          scale: view.getFloat32(offset + 16, true),
          offset: view.getFloat32(offset + 80, true),
          missingValue: view.getInt16(offset + 84, true),
          phase,
          firstBlock,
          firstValid: Number(view.getBigInt64(offset + 32, true)),
          lastValid: Number(view.getBigInt64(offset + 40, true)),
          validSamples: view.getBigUint64(offset + 48, true),
          expectedSamples: view.getBigUint64(offset + 56, true),
          presentBlocks,
        };
        if (!Number.isFinite(track.scale) || !track.scale ||
            !Number.isFinite(track.offset) ||
            track.presentCount > track.blockSlots) {
          return invalid;
        }
        tracks.push(track);
        if (!tracksByName[name]) tracksByName[name] = [];
        tracksByName[name].push(track);
        availableSignals |= 1 << signal;
      }

      const requestedSignals = view.getUint32(80, true);
      const missingRequired = view.getUint32(84, true);
      const missingOptional = view.getUint32(88, true);
      const requestedEventMask = view.getUint8(92);
      const missingEventMask = view.getUint8(93);
      const availableEventMask = view.getUint8(68);
      const sourceFlags = view.getUint8(69);
      // Reject ambiguous old browser copies as well as flagged server data.
      if ((view.getUint32(56, true) & 4) ||
          (version < 6 && view.getInt32(60, true) >= 720 &&
           (sourceFlags & (4 | 8)) && !(sourceFlags & (1 | 64)))) {
        return {valid: false, error: "report_history_time_unresolved"};
      }
      const metricValid = view.getUint32(96, true);
      const metricStr = view.getUint32(100, true);
      const metricSummary = view.getUint32(104, true);
      const metrics = [
        ["average_leak", 20, view.getInt32(108, true) / 1000],
        ["ahi", 0, view.getInt32(112, true) / 1000],
        ["oa_index", 1, view.getInt32(116, true) / 1000],
        ["ca_index", 2, view.getInt32(120, true) / 1000],
        ["ua_index", 3, view.getInt32(124, true) / 1000],
        ["hypopnea_index", 4, view.getInt32(128, true) / 1000],
        ["arousal_index", 5, view.getInt32(132, true) / 1000],
        ["mask_pressure_50", 6, view.getInt32(136, true) / 1000],
        ["average_pressure", 21, view.getInt32(76, true) / 1000],
        ["ipap_50", 22, view.getInt32(216, true) / 1000],
        ["ipap_95", 23, view.getInt32(220, true) / 1000],
        ["leak_50", 7, view.getInt32(140, true) / 1000],
        ["duration_min", 8, view.getUint32(144, true)],
        ["mask_pressure_95", 9, view.getInt32(148, true) / 1000],
        ["leak_95", 10, view.getInt32(152, true) / 1000],
        ["minute_ventilation_50", 11, view.getInt32(156, true) / 1000],
        ["minute_ventilation_95", 12, view.getInt32(160, true) / 1000],
        ["respiratory_rate_50", 13, view.getInt32(164, true) / 1000],
        ["respiratory_rate_95", 14, view.getInt32(168, true) / 1000],
        ["tidal_volume_50", 15, view.getInt32(172, true) / 1000],
        ["tidal_volume_95", 16, view.getInt32(176, true) / 1000],
        ["spo2_median", 17, view.getInt32(180, true) / 1000],
        ["spo2_threshold_minutes", 18, view.getUint32(184, true)],
        ["csr_minutes", 19, view.getUint32(188, true)],
      ];

      const result = {
        valid: true,
        state: missingRequired || missingEventMask ? "partial" : "ready",
        error: "",
        source_revision: revisionValue.toString(16).padStart(16, "0"),
        generation,
        sleep_day_epoch: view.getInt32(16, true),
        day_start: dayStart,
        day_end: dayEnd,
        start: sessions.length ? sessions[0].start : dayStart,
        end: sessions.length ? sessions[sessions.length - 1].end : dayEnd,
        duration_min: Math.round(durationMs / 60000),
        missing_required: signalStorePopcount(missingRequired),
        missing_streams: signalStorePopcount(
          missingRequired | missingOptional),
        streams: signalStorePopcount(requestedSignals),
        events_available: !!availableEventMask,
        requested_event_mask: requestedEventMask,
        missing_event_mask: missingEventMask,
        source_flags: sourceFlags,
        active: !!(sourceFlags & 32),
        sessions,
        stream_details: [],
        hypopnea_count: view.getUint32(192, true),
        ca_count: view.getUint32(196, true),
        oa_count: view.getUint32(200, true),
        ua_count: view.getUint32(204, true),
        arousal_count: view.getUint32(208, true),
        csr_count: view.getUint32(212, true),
        store: {tracks, tracksByName},
      };
      metrics.forEach(([field, index, value]) => {
        if (!(metricValid & (1 << index))) return;
        result[field] = value;
        result[field + "_source"] = signalStoreMetricSource(
          metricValid, metricStr, metricSummary, index);
      });
      result.statistics = {};
      result.settings = [];
      if (version >= 4) {
        const names = ["mask_pressure", "leak", "minute_ventilation",
          "respiratory_rate", "tidal_volume", "spo2", "pressure", "epap"];
        if (version >= 5) names.push("flow_limitation", "snore", "inspiration_time",
          "expiration_time", "ie_ratio", "target_ventilation", "pulse");
        for (let i = 0; i < names.length; i++) {
          const offset = i < 8 ? 232 + i * 24 : 520 + (i - 8) * 24;
          const flags = view.getUint32(offset, true);
          if (flags > 3 || flags === 2) return invalid;
          if (!(flags & 1)) continue;

          const stat = {
            min: flags & 2 ? view.getInt32(offset + 4, true) / 1000 : null,
            mean: view.getInt32(offset + 8, true) / 1000,
            median: view.getInt32(offset + 12, true) / 1000,
            p95: view.getInt32(offset + 16, true) / 1000,
            max: flags & 2 ? view.getInt32(offset + 20, true) / 1000 : null,
          };
          if (flags & 2 && stat.min > stat.max) return invalid;
          result.statistics[names[i]] = stat;
        }
        const settingsFlags = view.getUint32(424, true);
        const normalizedEnums = !!(settingsFlags & (1 << 23));
        const settingsMask = settingsFlags & ~(1 << 23);
        if (settingsMask >>> 23) return invalid;
        result.settings_need_refresh = !!settingsMask && !normalizedEnums;
        for (let i = 0; i < 23; i++) {
          result.settings.push(normalizedEnums && settingsMask & (1 << i)
            ? view.getInt32(428 + i * 4, true) / 1000 : null);
        }
      }
      if (version >= 5) {
        const recorded = Number(view.getBigUint64(688, true));
        const above = Number(view.getBigUint64(696, true));
        const threshold = view.getInt32(704, true) / 1000;
        if (above > recorded || threshold !== 24) return invalid;
        result.leak_duration = {recorded_ms: recorded, above_ms: above, threshold};
        result.daily_statistics = {};
        const names = ["mask_pressure", "pressure", "epap", "leak", "minute_ventilation",
          "respiratory_rate", "tidal_volume", "spo2", "target_ventilation", "inspiration_time", "ie_ratio"];
        for (let i = 0; i < names.length; i++) {
          const offset = 712 + i * 16;
          const mask = view.getUint32(offset, true);
          if (mask > 7) return invalid;
          if (!mask) continue;
          const stat = {};
          ["median", "p95", "max"].forEach((field, j) => {
            if (mask & (1 << j)) stat[field] = view.getInt32(offset + 4 + j * 4, true) / 1000;
          });
          result.daily_statistics[names[i]] = stat;
        }
      }
      if (result.ahi !== undefined && result.arousal_index !== undefined) {
        result.rdi = result.ahi + result.arousal_index;
      }

      SIGNAL_STORE_SIGNAL_NAMES.forEach((name, signal) => {
        if (!name || !(requestedSignals & (1 << signal))) return;
        const signalTracks = tracksByName[name] || [];
        result.stream_details.push({
          kind: "series",
          name,
          source: name,
          required: signal === 0 || signal === 5,
          complete: !!(availableSignals & (1 << signal)),
          provider: signalTracks.length && (sourceFlags & 1) ? "edf" :
            (signalTracks.length ? "spool" : "missing"),
          has_edf: signalTracks.length > 0 && !!(sourceFlags & 1),
          has_spool: signalTracks.length > 0 && !!(sourceFlags & 8),
          low_res: signalTracks.length > 0 && signalTracks.every(
            (track) => track.interval >= 60000),
        });
      });
      return result;
    }

    async function pollSignalStoreNight(token, nightId, signal, history = null) {
      const url = "/api/report/result?night=" + encodeURIComponent(nightId);
      if (!reportResultClientCache.has(url)) {
        const saved = (await readReportCache([url])).get(url);
        if (saved && saved.body instanceof ArrayBuffer) {
          try {
            const decoded = decodeSignalStoreNight(saved.body);
            if (decoded.valid) lruSet(reportResultClientCache, url,
              {etag: saved.etag, decoded}, REPORT_RESULT_CLIENT_CACHE_MAX);
          } catch (_) { /* A corrupt browser entry is a cache miss. */ }
        }
      }
      const prior = history && lruGet(reportResultClientCache, url)?.decoded;
      if (prior && prior.generation === history.report_generation &&
          prior.source_revision === history.report_revision) return {status: 200, result: prior};

      const offline = () => {
        const cached = lruGet(reportResultClientCache, url);
        if (history?.report_revision && (cached?.decoded.source_revision !== history.report_revision ||
            (history.report_generation && cached?.decoded.generation !== history.report_generation)))
          return {done: true, value: null};
        if (!cached) throw i18n.failure("report.no_browser_copy");
        return {done: true, value: {
          status: 200, result: cached.decoded, cached: true,
        }};
      };
      const timeoutValue = {status: 0, result: null};
      let revisionAtRequest;
      return pollReportFetch({
        active: () => !signal.aborted && token === reportLoadToken,
        maxAttempts: REPORT_RESULT_POLL_MAX_ATTEMPTS,
        delayMs: REPORT_POLL_DELAY_MS,
        timeoutValue,
        request: async () => {
          const cached = lruGet(reportResultClientCache, url);
          revisionAtRequest = reportBuildRevision();
          try {
            return await AirCANnect.http.requestBody(
              url, conditionalRequestOptions(cached, signal));
          } catch (error) {
            if (signal.aborted) throw error;
            return {response: null};
          }
        },
        handle: async ({response, body}) => {
          if (!response) return offline();
          const update = response.headers.get("X-Report-Update") || "";
          if (response.status === 304) {
            const cached = lruGet(reportResultClientCache, url);
            if (!cached) throw i18n.failure("report.cache_revalidation_failed");
            return {done: true, value: {
              status: 304,
              result: cached.decoded,
              update,
            }};
          }
          if (response.status === 200) {
            const buffer = body;
            if (signal.aborted || token !== reportLoadToken) return null;

            const decoded = decodeSignalStoreNight(buffer);
            if (!decoded.valid) throw i18n.failure("report.invalid_metadata");

            const revision = reportArtifactRevision(response);
            const generation = Number(
              response.headers.get("X-Report-Generation") || 0);
            if ((revision && revision !== decoded.source_revision) ||
                (generation && generation !== decoded.generation)) {
              throw i18n.failure("report.metadata_identity");
            }
            lruSet(reportResultClientCache, url, {
              etag: response.headers.get("ETag") || "",
              decoded,
            }, REPORT_RESULT_CLIENT_CACHE_MAX);
            void writeReportCache([{key: url, value: {
              etag: response.headers.get("ETag") || "", body: buffer,
            }, bytes: buffer.byteLength}]);
            return {done: true, value: {status: 200, result: decoded, update}};
          }
          if (response.status === 202) {
            timeoutValue.status = 202;
            timeoutValue.revision = revisionAtRequest;
            if (!history) AirCANnect.ui.message(
              "reportMsg", i18n.message("report.preparing"), true, true);
            return {done: false, waitForReport: true};
          }
          if (response.status === 404) {
            return {done: true, value: {status: 404, result: null}};
          }

          const text = new TextDecoder().decode(body);
          if (response.status === 503 && text.includes("storage_usb")) {
            return offline();
          }
          if (response.status === 503 && isTransientReportError(text)) {
            return {done: false};
          }
          throw i18n.failure(reportFailureMessage(text || i18n.message("report.metadata_failed")));
        },
      });
    }

    function reportSignalTracks(name, store = reportSignalStore) {
      if (oximetryView.source && oximetryChannels.includes(name)) return oximetryView.tracks?.[name] || [];
      return store && store.tracksByName && store.tracksByName[name] || [];
    }

    function signalStoreChartParts(definition) {
      if (!definition) return [];
      if (definition.type === "events") {
        return reportResult && reportResult.events_available ? ["events"] : [];
      }
      return (definition.series || [definition])
        .map((series) => series.key)
        .filter((name) => reportSignalTracks(name).length > 0);
    }

    function signalStoreExpandedChartKeys() {
      const visible = new Set(visibleReportChartOrder());
      return reportChartPreferences.order.filter((key) =>
        visible.has(key) && !reportChartPreferences.collapsed.has(key));
    }

    function signalStoreBaseLoadKeys(keys) {
      const result = Array.from(keys || []);
      if (result.some((key) => key !== "events") &&
          !result.includes("events") && reportResult.events_available) {
        result.unshift("events");
      }
      return result;
    }

    function signalStoreBlockPresent(track, slot) {
      return slot >= 0 && slot < track.blockSlots &&
        !!(track.presentBlocks[Math.floor(slot / 8)] & (1 << (slot % 8)));
    }

    function signalStoreChartWidth() {
      const chartHost = document.getElementById("reportCharts");
      return Math.max(320,
        chartHost ? chartHost.clientWidth : window.innerWidth || 800);
    }

    function signalStoreLevel(track, spanMs, from, to) {
      if (track.interval >= 1000) {
        return {name: "raw", interval: track.interval};
      }

      const width = signalStoreChartWidth();
      const alignedRawBytes = (to - from) / track.interval * 2;
      if (spanMs <= SIGNAL_STORE_RAW_CURVE_MAX_SPAN_MS &&
          alignedRawBytes <= SIGNAL_STORE_RAW_CURVE_MAX_BYTES) {
        return {name: "raw", interval: track.interval};
      }

      const targetCells = width * 2;
      const candidates = [{name: "raw", interval: track.interval}];
      if (track.lodMask & 1) candidates.push({name: "1s", interval: 1000});
      if (track.lodMask & 2) candidates.push({name: "10s", interval: 10000});
      candidates.sort((a, b) => a.interval - b.interval);
      return candidates.find((candidate) =>
        spanMs / candidate.interval <= targetCells) ||
        candidates[candidates.length - 1];
    }

    function signalStoreRawDisplayInterval(track, spanMs) {
      const targetBuckets = signalStoreChartWidth();
      const interval = Math.ceil(
        spanMs / targetBuckets / track.interval) * track.interval;
      return Math.max(track.interval, interval);
    }

    function signalStoreLevelBlockBytes(track, level) {
      return SIGNAL_STORE_BLOCK_MS / level.interval *
        (level.name === "raw" ? 2 : 4);
    }

    function signalStoreTransportTileBlocks(track, level) {
      const bytesPerBlock = signalStoreLevelBlockBytes(track, level);
      let tileBlocks = 1;
      while (tileBlocks < SIGNAL_STORE_MAX_TILE_BLOCKS &&
             bytesPerBlock * tileBlocks * 2 <= SIGNAL_STORE_TILE_MAX_BYTES) {
        tileBlocks *= 2;
      }
      return tileBlocks;
    }

    function signalStoreTransportTileRange(track, level, blockStart) {
      const trackEnd = track.firstBlock +
        track.blockSlots * SIGNAL_STORE_BLOCK_MS;
      if (level.interval >= (level.name === "raw" ? 1000 : 10000)) {
        return {from: track.firstBlock, to: trackEnd};
      }

      const tileDuration = signalStoreTransportTileBlocks(track, level) *
        SIGNAL_STORE_BLOCK_MS;
      const tileStart = Math.floor(blockStart / tileDuration) * tileDuration;
      return {
        from: Math.max(track.firstBlock, tileStart),
        to: Math.min(trackEnd, tileStart + tileDuration),
      };
    }

    function signalStoreCacheKey(track, level, blockStart, context) {
      return [context.nightId, context.generation, track.signal,
        track.interval, track.trackIndex, level.name, blockStart].join(":");
    }

    function signalStoreTouchBlock(key, track, context) {
      const entry = reportSignalBlockCache.get(key);
      if (!entry) return null;

      if ((!entry.closed && entry.revision !== context.revision) ||
          entry.scale !== track.scale || entry.offset !== track.offset ||
          entry.missingValue !== track.missingValue ||
          entry.phase !== track.phase) {
        reportSignalBlockCache.delete(key);
        return null;
      }

      reportSignalBlockCache.delete(key);
      reportSignalBlockCache.set(key, entry);
      return entry;
    }

    function trimSignalStoreBlockCache() {
      let bytes = 0;
      reportSignalBlockCache.forEach((entry) => {
        bytes += entry.buffer.byteLength +
          SIGNAL_STORE_BLOCK_CACHE_ENTRY_OVERHEAD;
      });
      while (bytes > SIGNAL_STORE_BLOCK_CACHE_MAX_BYTES) {
        const key = reportSignalBlockCache.keys().next().value;
        if (key === undefined) break;
        bytes -= reportSignalBlockCache.get(key).buffer.byteLength +
          SIGNAL_STORE_BLOCK_CACHE_ENTRY_OVERHEAD;
        reportSignalBlockCache.delete(key);
      }
    }

    function signalStoreFirstSample(track, blockStart) {
      let remainder = blockStart % track.interval;
      if (remainder < 0) remainder += track.interval;
      let delta = track.phase - remainder;
      if (delta < 0) delta += track.interval;
      return blockStart + delta;
    }

    function newSignalStoreRawBucket(points, lo, interval) {
      return {
        points,
        lo,
        interval,
        bucket: null,
        firstTime: null,
        firstValue: 0,
        minimumTime: null,
        minimumValue: 0,
        maximumTime: null,
        maximumValue: 0,
        lastTime: null,
        lastValue: 0,
        haveValue: true,
      };
    }

    function flushSignalStoreRawBucket(bucket) {
      if (bucket.firstTime === null) return;

      const selected = [
        {t: bucket.firstTime, value: bucket.firstValue},
        {t: bucket.minimumTime, value: bucket.minimumValue},
        {t: bucket.maximumTime, value: bucket.maximumValue},
        {t: bucket.lastTime, value: bucket.lastValue},
      ];
      selected.sort((a, b) => a.t - b.t);
      selected.forEach((point, index) => {
        if (!index || point.t !== selected[index - 1].t) {
          bucket.points.push({t: point.t, value: point.value});
        }
      });
      bucket.firstTime = null;
      bucket.minimumTime = null;
      bucket.maximumTime = null;
      bucket.lastTime = null;
    }

    function addSignalStoreRawSample(bucket, t, value) {
      const bucketIndex = Math.floor((t - bucket.lo) / bucket.interval);
      if (bucket.firstTime !== null && bucket.bucket !== bucketIndex) {
        flushSignalStoreRawBucket(bucket);
      }
      if (bucket.firstTime === null) {
        bucket.bucket = bucketIndex;
        bucket.firstTime = t;
        bucket.firstValue = value;
        bucket.minimumTime = t;
        bucket.minimumValue = value;
        bucket.maximumTime = t;
        bucket.maximumValue = value;
      } else {
        if (value < bucket.minimumValue) {
          bucket.minimumTime = t;
          bucket.minimumValue = value;
        }
        if (value > bucket.maximumValue) {
          bucket.maximumTime = t;
          bucket.maximumValue = value;
        }
      }
      bucket.lastTime = t;
      bucket.lastValue = value;
    }

    function markSignalStoreRawGap(bucket, t) {
      flushSignalStoreRawBucket(bucket);
      if (bucket.haveValue) {
        bucket.points.push({gap: true, t});
      }
      bucket.haveValue = false;
    }

    function decodeSignalStoreBlock(buffer, byteOffset, track, level,
                                    blockStart, blockBytes, lo, hi,
                                    rawDisplayInterval = 0,
                                    rawBucketState = null) {
      const view = new DataView(buffer, byteOffset, blockBytes);
      const points = [];
      const cells = SIGNAL_STORE_BLOCK_MS / level.interval;
      const firstSample = level.name === "raw"
        ? signalStoreFirstSample(track, blockStart) : blockStart;
      const firstCell = Math.max(0, level.name === "raw"
        ? Math.ceil((lo - firstSample) / level.interval)
        : Math.ceil((lo - firstSample) / level.interval) - 1);
      const endCell = Math.min(cells,
        Math.floor((hi - firstSample) / level.interval) + 1);
      // A leading missing cell must break the line from the preceding block.
      let haveValue = true;
      const reducedRaw = level.name === "raw" &&
        rawDisplayInterval > level.interval;
      const rawBucket = reducedRaw ? (rawBucketState ||
        newSignalStoreRawBucket(points, lo, rawDisplayInterval)) : null;
      if (rawBucketState) haveValue = rawBucketState.haveValue;

      for (let i = firstCell; i < endCell; i++) {
        const offset = level.name === "raw" ? i * 2 : i * 4;
        const t = firstSample + i * level.interval;
        const minimum = view.getInt16(offset, true);
        const maximum = level.name === "raw"
          ? minimum : view.getInt16(offset + 2, true);
        if (minimum === track.missingValue ||
            maximum === track.missingValue ||
            t >= blockStart + SIGNAL_STORE_BLOCK_MS) {
          if (rawBucket) {
            markSignalStoreRawGap(rawBucket, t);
          } else if (haveValue) {
            points.push({gap: true, t});
          }
          haveValue = false;
          continue;
        }

        const min = minimum * track.scale + track.offset;
        const max = maximum * track.scale + track.offset;
        if (rawBucket) {
          addSignalStoreRawSample(rawBucket, t, min);
        } else if (level.name === "raw") {
          points.push({t, value: min});
        } else {
          points.push({
            t,
            end: t + level.interval,
            min: Math.min(min, max),
            max: Math.max(min, max),
            value: (min + max) / 2,
            envelope: true,
          });
        }
        haveValue = true;
        if (rawBucket) rawBucket.haveValue = true;
      }
      if (rawBucket) {
        rawBucket.haveValue = haveValue;
        if (!rawBucketState) flushSignalStoreRawBucket(rawBucket);
      }
      return points;
    }

    async function fetchSignalStoreBlocks(track, level, from, to, context) {
      const blockCount = (to - from) / SIGNAL_STORE_BLOCK_MS;
      const url = "/api/report/plot?night=" +
        encodeURIComponent(context.nightId) + "&part=signal&track=" +
        track.metadataIndex + "&from=" + from + "&to=" + to +
        "&level=" + encodeURIComponent(level.name) +
        "&v=" + context.generation + "." + encodeURIComponent(context.revision);
      const needed = (tracks, lo, hi) => {
        if (!tracks.includes(track)) return false;
        const window = signalTrackWindow(track, lo, hi);
        if (!window || window.level.name !== level.name) return false;
        const margin = SIGNAL_STORE_PREFETCH_BLOCKS * SIGNAL_STORE_BLOCK_MS;
        const end = Math.min(to, window.to + margin);
        for (let b = Math.max(from, window.from - margin); b < end; b += SIGNAL_STORE_BLOCK_MS) {
          if (signalStoreBlockPresent(track, (b - track.firstBlock) / SIGNAL_STORE_BLOCK_MS)) return true;
        }
        return false;
      };
      const loaded = await shareReportBlock(url, context.signal, needed, signal =>
        pollReportPlot(url, signal, () => !signal.aborted, ({response, body}) => {
          if (response.status !== 200 && response.status !== 204) {
            const text = new TextDecoder().decode(body);
            throw i18n.failure(reportFailureMessage(text || i18n.message("report.signal_failed")));
          }

          const revision = reportArtifactRevision(response);
          const generation = Number(
            response.headers.get("X-Report-Generation") || 0);
          const responseTrack = Number(
            response.headers.get("X-Report-Track"));
          const present = response.headers.get("X-Report-Present-Blocks") || "";
          const interval = Number(
            response.headers.get("X-Report-Interval-Ms") || 0);
          const envelope = response.headers.get("X-Report-Envelope") === "1";
          if ((revision && revision !== context.revision) ||
              generation !== context.generation ||
              responseTrack !== track.trackIndex ||
              present.length !== blockCount || /[^01]/.test(present) ||
              interval !== level.interval ||
              envelope !== (level.name !== "raw")) {
            throw i18n.failure("report.signal_identity");
          }

          const buffer = body;

          const blockBytes = SIGNAL_STORE_BLOCK_MS / level.interval *
            (envelope ? 4 : 2);
          let presentCount = 0;
          for (let i = 0; i < present.length; i++) {
            if (present[i] === "1") presentCount++;
          }
          if (buffer.byteLength !== presentCount * blockBytes) {
            throw i18n.failure("report.signal_payload");
          }

          for (let i = 0; i < blockCount; i++) {
            const blockStart = from + i * SIGNAL_STORE_BLOCK_MS;
            const slot = (blockStart - track.firstBlock) / SIGNAL_STORE_BLOCK_MS;
            if ((present[i] === "1") !== signalStoreBlockPresent(track, slot)) {
              throw i18n.failure("report.signal_coverage");
            }
          }

          let packedOffset = 0;
          const saved = [];
          for (let i = 0; i < blockCount; i++) {
            if (present[i] !== "1") continue;

            const blockStart = from + i * SIGNAL_STORE_BLOCK_MS;
            const key = signalStoreCacheKey(track, level, blockStart, context);
            const cached = signalStoreTouchBlock(key, track, context);
            if (cached && cached.closed &&
                blockStart + SIGNAL_STORE_BLOCK_MS <= track.lastValid) {
              packedOffset += blockBytes;
              continue;
            }
            const entry = {
              buffer: buffer.slice(packedOffset, packedOffset + blockBytes),
              revision: context.revision,
              closed: blockStart + SIGNAL_STORE_BLOCK_MS <= track.lastValid,
              scale: track.scale,
              offset: track.offset,
              missingValue: track.missingValue,
              phase: track.phase,
            };
            reportSignalBlockCache.set(key, entry);
            saved.push({key: signalStorePersistentKey(key, context),
              value: entry, bytes: entry.buffer.byteLength});
            packedOffset += blockBytes;
          }
          void writeReportCache(saved);
          trimSignalStoreBlockCache();
          return {done: true, value: true};
        }));
      if (!loaded && context.active()) {
        throw i18n.failure("report.signal_not_ready");
      }
      return loaded;
    }

    async function ensureSignalStoreTrackBlocks(track, level, from, to,
                                                context) {
      if (!context.active()) return;

      const absent = [];
      for (let block = from; block < to; block += SIGNAL_STORE_BLOCK_MS) {
        const slot = (block - track.firstBlock) / SIGNAL_STORE_BLOCK_MS;
        const key = signalStoreCacheKey(track, level, block, context);
        if (signalStoreBlockPresent(track, slot) &&
            !signalStoreTouchBlock(key, track, context)) absent.push(key);
      }
      const stored = await readReportCache(
        absent.map((key) => signalStorePersistentKey(key, context)));
      if (!context.active()) return;
      absent.forEach((key) => {
        const entry = stored.get(signalStorePersistentKey(key, context));
        if (entry && entry.revision === context.revision &&
            entry.buffer instanceof ArrayBuffer &&
            entry.buffer.byteLength === signalStoreLevelBlockBytes(track, level)) {
          reportSignalBlockCache.set(key, entry);
        }
      });
      trimSignalStoreBlockCache();

      const runs = [];
      for (let cursor = from; cursor < to;) {
        const tile = signalStoreTransportTileRange(track, level, cursor);
        cursor = tile.to;
        const requestedFrom = Math.max(from, tile.from);
        const requestedTo = Math.min(to, tile.to);
        if (!(requestedTo > requestedFrom)) continue;

        let missing = false;
        for (let block = requestedFrom; block < requestedTo;
             block += SIGNAL_STORE_BLOCK_MS) {
          const slot = (block - track.firstBlock) / SIGNAL_STORE_BLOCK_MS;
          if (!signalStoreBlockPresent(track, slot)) continue;

          const key = signalStoreCacheKey(track, level, block, context);
          if (!signalStoreTouchBlock(key, track, context)) missing = true;
        }
        if (missing) runs.push(tile);
      }

      if (runs.length && context.offline) {
        throw i18n.failure("report.range_not_saved");
      }
      await runReportFetchJobs(runs.map((run) => () =>
        fetchSignalStoreBlocks(
          track, level, run.from, run.to, context)), 1);
    }

    function appendSignalStorePoints(target, source, blockStart) {
      if (!source.length) {
        if (target.length && !target[target.length - 1].gap) {
          target.push({gap: true, t: blockStart});
        }
        return;
      }
      source.forEach((point) => {
        const previous = target.length ? target[target.length - 1] : null;
        if (point.gap && previous && previous.gap) return;
        if (previous && !point.gap && !previous.gap &&
            point.t === previous.t) {
          target[target.length - 1] = point;
          return;
        }
        target.push(point);
      });
    }

    function signalTrackWindow(track, lo, hi) {
      const trackEnd = track.firstBlock +
        track.blockSlots * SIGNAL_STORE_BLOCK_MS;
      const from = Math.max(track.firstBlock,
        Math.floor(lo / SIGNAL_STORE_BLOCK_MS) * SIGNAL_STORE_BLOCK_MS);
      const to = Math.min(trackEnd,
        Math.ceil(hi / SIGNAL_STORE_BLOCK_MS) * SIGNAL_STORE_BLOCK_MS);
      return to > from ? {from, to, trackEnd, level:signalStoreLevel(track, hi - lo, from, to)} : null;
    }

    async function loadSignalStoreTrack(track, lo, hi, context) {
      if (track.file) return loadSourceTrack(track,lo,hi,context);
      const window = signalTrackWindow(track, lo, hi);
      if (!window) return [];
      const {from, to, trackEnd, level} = window;
      await ensureSignalStoreTrackBlocks(track, level, from, to, context);
      if (!context.active()) return [];

      const points = [];
      const rawDisplayInterval = level.name === "raw"
        ? signalStoreRawDisplayInterval(track, hi - lo) : 0;
      const rawBucketState = rawDisplayInterval > level.interval
        ? newSignalStoreRawBucket(points, lo, rawDisplayInterval) : null;
      for (let block = from; block < to; block += SIGNAL_STORE_BLOCK_MS) {
        const slot = (block - track.firstBlock) / SIGNAL_STORE_BLOCK_MS;
        const present = signalStoreBlockPresent(track, slot);
        const entry = present ? signalStoreTouchBlock(
          signalStoreCacheKey(track, level, block, context), track, context) : null;

        if (present && !entry) throw i18n.failure("report.block_unavailable");

        if (rawBucketState && !entry) {
          markSignalStoreRawGap(rawBucketState, Math.max(block, lo));
          continue;
        }

        const visible = entry ? decodeSignalStoreBlock(
          entry.buffer, 0, track, level, block, entry.buffer.byteLength, lo, hi,
          rawDisplayInterval, rawBucketState) : [];

        if (!rawBucketState) {
          appendSignalStorePoints(points, visible, Math.max(block, lo));
        }
      }
      if (rawBucketState) flushSignalStoreRawBucket(rawBucketState);

      if (context.prefetchJobs && !context.offline) {
        const margin = SIGNAL_STORE_PREFETCH_BLOCKS * SIGNAL_STORE_BLOCK_MS;
        const ranges = [
          {from: Math.max(track.firstBlock, from - margin), to: from},
          {from: to, to: Math.min(trackEnd, to + margin)},
        ];
        ranges.filter((range) => range.to > range.from).forEach((range) => {
          context.prefetchJobs.push(() => ensureSignalStoreTrackBlocks(
            track, level, range.from, range.to, context));
        });
      }
      return points;
    }

    function mergeSignalStoreTracks(series) {
      const points = series.flat().sort((a, b) => a.t - b.t);
      const merged = [];
      points.forEach((point) => {
        const previous = merged.length ? merged[merged.length - 1] : null;
        if (point.gap && previous && previous.gap) return;
        if (previous && !point.gap && !previous.gap &&
            point.t === previous.t) {
          merged[merged.length - 1] = point;
        } else {
          merged.push(point);
        }
      });
      return merged;
    }

    function mergeOximetryTracks(series) {
      // An empty cell in one file must not break valid data from the other.
      const points=series.flat().sort((a,b)=>a.t-b.t), out=[];
      let last=null;
      for (const p of points) {
        if (p.gap) continue;
        if (last && last.t===p.t && last.envelope && p.envelope) {
          includeOximetryExtrema(last,p.min,p.max);
          continue;
        }
        if (last && p.t > last.end) out.push({t:last.end,gap:true});
        out.push(p);
        last=p;
      }
      return out;
    }

    function decodeSignalStoreEvents(buffer, expected) {
      const bytes = new Uint8Array(buffer);
      const view = new DataView(buffer);
      if (buffer.byteLength < SIGNAL_STORE_EVENT_HEADER_BYTES ||
          !signalStoreMagic(bytes, "ACREVT01") ||
          view.getUint16(8, true) !== 1 ||
          view.getUint16(10, true) !== SIGNAL_STORE_EVENT_HEADER_BYTES ||
          view.getUint32(12, true) !== buffer.byteLength ||
          view.getUint32(20, true) !== expected.generation ||
          view.getBigUint64(24, true).toString(16).padStart(16, "0") !==
            expected.revision) {
        throw i18n.failure("report.invalid_events");
      }

      const blockCount = view.getUint16(40, true);
      const eventCount = view.getUint32(44, true);
      const recordsOffset = SIGNAL_STORE_EVENT_HEADER_BYTES + blockCount * 8;
      if (!blockCount || blockCount > SIGNAL_STORE_MAX_BLOCKS ||
          recordsOffset + eventCount * 16 !== buffer.byteLength) {
        throw i18n.failure("report.invalid_events");
      }

      const events = [];
      for (let i = 0; i < eventCount; i++) {
        const offset = recordsOffset + i * 16;
        events.push({
          t: Number(view.getBigInt64(offset, true)),
          duration: view.getInt32(offset + 8, true),
          code: view.getUint16(offset + 12, true),
          flags: view.getUint16(offset + 14, true),
        });
      }
      return events;
    }

    async function loadSignalStoreEvents(context) {
      if (!context.active()) return [];

      const key = [context.nightId, context.generation,
        context.revision, "events"].join(":");
      const cached = lruGet(reportEventClientCache, key);
      if (cached) return cached;

      const saved = (await readReportCache([key])).get(key);
      if (!context.active()) return [];
      if (saved instanceof ArrayBuffer) {
        try {
          const events = decodeSignalStoreEvents(saved, context);
          lruSet(reportEventClientCache, key, events, SIGNAL_STORE_EVENT_CACHE_MAX);
          return events;
        } catch (_) { /* Refetch an invalid browser entry. */ }
      }
      if (context.offline) throw i18n.failure("report.events_not_saved");

      const url = "/api/report/plot?night=" +
        encodeURIComponent(context.nightId) + "&part=events&v=" +
        context.generation + "." + encodeURIComponent(context.revision);
      const events = await pollReportPlot(url, context.signal, context.active,
        ({response, body}) => {
          if (response.status !== 200) {
            const text = new TextDecoder().decode(body);
            throw i18n.failure(reportFailureMessage(text || i18n.message("report.events_failed")));
          }
          const decoded = decodeSignalStoreEvents(body, context);
          void writeReportCache([{key, value: body, bytes: body.byteLength}]);
          return {done: true, value: decoded};
        });
      if (!context.active()) return [];
      if (!events) throw i18n.failure("report.events_not_ready");

      lruSet(reportEventClientCache, key, events,
        SIGNAL_STORE_EVENT_CACHE_MAX);
      return events;
    }

    async function fetchSignalStoreChart(definition, lo, hi, context) {
      if (definition.type === "events") {
        return {events: await loadSignalStoreEvents(context), series: {}};
      }

      const decoded = {events: [], series: {}};
      for (const series of definition.series || [definition]) {
        const tracks = reportSignalTracks(series.key, context.store);
        const values = [];
        for (const track of tracks) {
          values.push(await loadSignalStoreTrack(
            track, lo, hi, context));
          if (!context.active()) return null;
        }
        if (tracks.length) {
          decoded.series[series.key] = tracks[0].file
            ? mergeOximetryTracks(values) : mergeSignalStoreTracks(values);
        }
      }
      return decoded;
    }

    function publishSignalStoreBaseChart(key, decoded, render = true) {
      const definition = reportChartDefinition(key);
      if (!definition || !decoded) return;
      if (definition.type === "events") {
        reportBaseEvents = decoded.events || [];
        if (!reportZoom || !signalStoreRangeChartReady("events")) {
          reportEvents = reportBaseEvents;
        }
      } else {
        Object.keys(decoded.series || {}).forEach((name) => {
          reportBaseSeries[name] = decoded.series[name];
          if (!reportZoom || !signalStoreRangeChartReady(key)) {
            reportSeries[name] = decoded.series[name];
          }
        });
      }
      reportBaseLoadedCharts.add(key);
      if (render && !updateRenderedReportChart(key)) renderReportCharts();
    }

    function loadSignalStoreBaseChart(key, token, signal) {
      if (reportBaseLoadedCharts.has(key)) return Promise.resolve(true);
      const pending = reportBaseChartPromises.get(key);
      if (pending) return pending;

      const definition = reportChartDefinition(key);
      const sourceView = oximetryChannels.includes(key) ? oximetryView : null;
      // The overview survives session toggles. Only its drawing range is filtered.
      const range = sourceView?.source ? reportTimeBounds([], sourceView.records) : reportResult;
      if (!definition || !range || !(range.end > range.start)) return Promise.resolve(false);

      const context = {
        nightId: reportCurrentNightId,
        revision: reportCurrentRevision,
        generation: reportCurrentGeneration,
        store: reportSignalStore,
        offline: reportOffline,
        signal,
        active: () => (!sourceView || sourceView === oximetryView) &&
          !signal.aborted && token === reportLoadToken &&
          context.nightId === reportCurrentNightId &&
          context.generation === reportCurrentGeneration &&
          context.revision === reportCurrentRevision,
      };
      if (reportBaseChartFailures.delete(key)) {
        if (!updateRenderedReportChart(key)) renderReportCharts();
      }
      const promise = fetchSignalStoreChart(
        definition, range.start, range.end, context)
        .then((decoded) => {
          if (!decoded || !context.active()) return false;
          reportBaseChartFailures.delete(key);
          publishSignalStoreBaseChart(key, decoded);
          return true;
        })
        .catch((error) => {
          if (!context.active()) return false;
          reportBaseChartFailures.set(key, error);
          if (!updateRenderedReportChart(key)) renderReportCharts();
          throw error;
        })
        .finally(() => {
          if (reportBaseChartPromises.get(key) === promise) {
            reportBaseChartPromises.delete(key);
          }
        });
      reportBaseChartPromises.set(key, promise);
      return promise;
    }

    async function loadSignalStoreBase(token, nightId, night, signal) {
      activateSignalStoreNight(
        nightId,
        reportResult.source_revision,
        reportResult.generation,
        reportResult.store);
      renderReportSummary();
      renderReportCharts();

      const keys = signalStoreBaseLoadKeys(signalStoreExpandedChartKeys());
      const files = nightOximetryFiles(night);
      const jobs = keys.filter(key => !files.length || !oximetryChannels.includes(key))
        .map(key => () => loadSignalStoreBaseChart(key, token, signal));
      if (files.length) {
        // One of the four existing fetch slots resolves and loads oximetry.
        // CPAP plots need neither that index nor its source choice.
        jobs.unshift(async () => {
          await selectOximetrySource(night, token, signal, undefined, files, night.oximetryOnly ? 3 : 1);
          if (signal.aborted || token !== reportLoadToken || oximetryView.source) return;
          for (const key of keys.filter(k => oximetryChannels.includes(k)))
            await loadSignalStoreBaseChart(key, token, signal);
        });
      } else {
        await selectOximetrySource(night, token, signal, undefined, files);
      }
      await runReportFetchJobs(jobs, 4);
      return token === reportLoadToken;
    }

    async function ensureSignalStoreChartLoaded(key, loadDetail = true) {
      if (!reportSignalStore || !reportCurrentNightId) return;
      const token = reportLoadToken;
      let controller = reportLoadAbortController;
      let ownsController = false;
      if (!controller) {
        controller = new AbortController();
        reportLoadAbortController = controller;
        ownsController = true;
      }
      try {
        const keys = signalStoreBaseLoadKeys([key]);
        await runReportFetchJobs(keys.map((chartKey) =>
          () => loadSignalStoreBaseChart(
            chartKey, token, controller.signal)), 1);
        if (loadDetail && reportZoom && token === reportLoadToken) {
          ensureSignalStoreRangeLoaded(
            reportZoom.start, reportZoom.end, [key]);
        }
      } catch (error) {
        if (token === reportLoadToken && !controller.signal.aborted &&
            !Array.from(reportBaseChartFailures.values()).includes(error)) {
          AirCANnect.ui.message("reportMsg", i18n.error(error), false, true);
        }
      } finally {
        if (ownsController && reportLoadAbortController === controller) {
          reportLoadAbortController = null;
        }
      }
    }

    function signalStoreRangeKey(from, to) {
      return [reportCurrentNightId, reportCurrentGeneration, oximetryView.source, from, to].join(":");
    }

    function currentSignalStoreRangeKey() {
      if (!reportZoom || !reportCurrentNightId || (!reportCurrentGeneration && !oximetryView.source)) {
        return "";
      }
      const range = reportRangeWindow(reportZoom.start, reportZoom.end);
      return range ? signalStoreRangeKey(range.from, range.to) : "";
    }

    function signalStoreRangeChartReady(key) {
      const current = currentSignalStoreRangeKey();
      return !!(current && reportRangeView && reportRangeView.key === current &&
        reportRangeView.loadedCharts.has(key));
    }

    function applySignalStoreRangeChart(entry, key) {
      if (!entry || entry.key !== currentSignalStoreRangeKey()) return;
      const definition = reportChartDefinition(key);
      if (!definition) return;
      if (definition.type === "events") {
        reportEvents = entry.events || reportBaseEvents;
      } else {
        (definition.series || [definition]).forEach((series) => {
          if (Object.prototype.hasOwnProperty.call(entry.series, series.key)) {
            reportSeries[series.key] = entry.series[series.key];
          }
        });
      }
    }

    function startSignalStoreRangeWorker(entry) {
      if (!entry || entry.promise || !entry.requestedCharts.size) return;
      const controller = reportRangeAbortController || new AbortController();
      reportRangeAbortController = controller;
      const token = ++reportRangeToken;
      const context = {
        nightId: reportCurrentNightId,
        revision: reportCurrentRevision,
        generation: reportCurrentGeneration,
        store: reportSignalStore,
        offline: reportOffline,
        prefetchJobs: [],
        detail: true,
        signal: controller.signal,
        active: () => !controller.signal.aborted &&
          token === reportRangeToken &&
          entry === reportRangeView &&
          context.nightId === reportCurrentNightId &&
          context.generation === reportCurrentGeneration &&
          context.revision === reportCurrentRevision,
      };
      const promise = (async () => {
        while (context.active()) {
          const keys = Array.from(entry.requestedCharts)
            .filter((key) => !entry.loadedCharts.has(key));
          entry.requestedCharts.clear();
          if (!keys.length) break;

          await runReportFetchJobs(keys.map((key) => async () => {
            const definition = reportChartDefinition(key);
            if (!definition) return;
            try {
              const decoded = await fetchSignalStoreChart(
                definition, entry.from, entry.to, context);
              if (!decoded || !context.active()) return;

              if (definition.type === "events") {
                entry.events = decoded.events;
              } else {
                Object.assign(entry.series, decoded.series);
              }
              entry.failedCharts.delete(key);
              entry.loadedCharts.add(key);
              applySignalStoreRangeChart(entry, key);
              if (!updateRenderedReportChart(key)) renderReportCharts();
            } catch (error) {
              if (!context.active()) return;
              entry.failedCharts.set(key, error);
              if (!updateRenderedReportChart(key)) renderReportCharts();
            }
          }), 4);
        }

        // All requested charts are published before adjacent blocks compete for I/O.
        if (context.active()) {
          void runReportFetchJobs(context.prefetchJobs, 1).catch((error) => {
            if (context.active()) console.warn("Report prefetch failed", error);
          });
        }
      })().catch((error) => {
        if (context.active()) {
          AirCANnect.ui.message("reportMsg", i18n.error(error), false, true);
        }
      }).finally(() => {
        const restart = context.active() && entry.requestedCharts.size > 0;
        if (entry.promise === promise) entry.promise = null;
        if (restart) startSignalStoreRangeWorker(entry);
      });
      entry.promise = promise;
    }

    function ensureSignalStoreRangeLoaded(lo, hi, requestedKeys) {
      if (!reportCurrentNightId || (!reportCurrentGeneration && !oximetryView.source)) return;
      const range = reportRangeWindow(lo, hi);
      if (!range) return;
      const key = signalStoreRangeKey(range.from, range.to);
      if (reportRangeView?.key !== key) {
        replaceReportRangeRequest(range);
        reportRangeView = {
          key,
          from: range.from,
          to: range.to,
          series: {},
          events: reportBaseEvents,
          loadedCharts: new Set(),
          failedCharts: new Map(),
          requestedCharts: new Set(),
          promise: null,
        };
        reportSeries = {...reportBaseSeries};
        reportEvents = reportBaseEvents;
      }

      const entry = reportRangeView;
      const keys = requestedKeys || signalStoreExpandedChartKeys();
      keys.forEach((chartKey) => {
        if (entry.loadedCharts.has(chartKey)) {
          applySignalStoreRangeChart(entry, chartKey);
        } else if (requestedKeys) {
          if (entry.failedCharts.delete(chartKey)) {
            if (!updateRenderedReportChart(chartKey)) renderReportCharts();
          }
          entry.requestedCharts.add(chartKey);
        } else if (!entry.failedCharts.has(chartKey)) {
          entry.requestedCharts.add(chartKey);
        }
      });
      startSignalStoreRangeWorker(entry);
    }

    async function loadSelectedReportNight(preserveView = false) {
      if (reportViewMode === "period") return loadReportPeriod();
      cancelReportLoadRequest();
      const night = selectedReportNight();
      if (!night) {
        resetReportData();
        renderReportSummary();
        return;
      }

      const controller = new AbortController();
      reportLoadAbortController = controller;
      const nightId = reportNightLoadKey(night);
      const keepView = preserveView && nightId === reportCurrentNightId &&
        !!reportResult;
      const savedZoom = keepView ? reportZoom : null;
      const token = ++reportLoadToken;
      reportOffline = false;
      if (!keepView) {
        resetReportData();
        renderReportSummary();
      }

      AirCANnect.ui.message("reportMsg", i18n.message("report.loading"), true, true);
      try {
        const res = night.oximetryOnly ? {status:200, result:{
          state:"ready", oximetryOnly:true, start:night.start, end:night.end, sessions:[],
          events_available:false, source_revision:"", generation:0, store:{tracks:[],tracksByName:{}},
        }} : await pollSignalStoreNight(token, nightId, controller.signal);
        if (!res || token !== reportLoadToken) return;
        if (res.status === 404) {
          AirCANnect.ui.message("reportMsg", i18n.message("report.night_not_found"), false, true);
          return;
        }
        if (res.status === 202 && !res.result) {
          AirCANnect.ui.message("reportMsg", i18n.message("report.preparing"), true, true);
          reportNightWaiting = res.revision;
          if (reportBuildRevision() !== reportNightWaiting) void loadSelectedReportNight(true);
          return;
        }
        if ((res.status !== 200 && res.status !== 304) || !res.result) {
          AirCANnect.ui.message("reportMsg", i18n.message("report.not_ready"), false, true);
          renderReportSummary();
          return;
        }
        if (res.result.state !== "ready" && res.result.state !== "partial") {
          AirCANnect.ui.message(
            "reportMsg", res.result.error || i18n.message("report.incomplete"), false, true);
          renderReportSummary();
          return;
        }

        const changed = !keepView ||
          res.result.source_revision !== reportCurrentRevision ||
          res.result.generation !== reportCurrentGeneration;
        reportOffline = !!res.cached;
        if (changed) {
          const savedPin = keepView ? reportPinnedTime : null;
          if (keepView) resetReportData();
          reportResult = res.result;
          reportZoom = savedZoom;
          setReportPin(savedPin);

          const loaded = await loadSignalStoreBase(
            token, nightId, night, controller.signal);
          if (!loaded || token !== reportLoadToken) return;
        } else {
          reportBaseChartPromises.clear();
          if (reportRangeView) reportRangeView.promise = null;

          const keys = signalStoreBaseLoadKeys(signalStoreExpandedChartKeys());
          await runReportFetchJobs(keys.map((key) =>
            () => loadSignalStoreBaseChart(key, token, controller.signal)), 4);
          if (token !== reportLoadToken) return;

          if (reportZoom) {
            ensureSignalStoreRangeLoaded(reportZoom.start, reportZoom.end);
          }
          await selectOximetrySource(night, token, controller.signal);
        }

        if (token !== reportLoadToken) return;
        renderReportSummary();
        renderReportCharts();
        const update = res.update === REPORT_RETAINED_REASON ? "" : res.update;
        AirCANnect.ui.message("reportMsg",
          res.cached ? i18n.message("report.browser_copy") : update
            ? update === "pending"
              ? i18n.message("report.update_pending")
              : update === REPORT_LOW_SPACE_REASON
              ? REPORT_LOW_SPACE_NOTICE
              : i18n.message("report.saved_update_failed", {error: i18n.error(update)})
            : reportResult.active
            ? i18n.message("report.recording_through", {time: fmtReportClock(reportResult.end)})
            : reportResult.state === "partial"
            ? i18n.message("report.loaded_partial")
            : i18n.message("report.loaded"), !update || update === "pending" ||
                update === REPORT_LOW_SPACE_REASON, !!(update || res.cached));
        if (reportSummaryScope === "sessions") void loadReportPeriod();
      } catch (error) {
        if (token !== reportLoadToken) return;
        // A plot read has its own localized error badge. The night itself is usable.
        if (Array.from(reportBaseChartFailures.values()).includes(error)) {
          AirCANnect.ui.clearMessage("reportMsg");
          return;
        }
        AirCANnect.ui.message("reportMsg", reportOffline
          ? i18n.message("report.offline_error", {error: i18n.error(error)})
          : i18n.error(error), false, true);
      } finally {
        if (reportLoadAbortController === controller) {
          reportLoadAbortController = null;
        }
      }
    }

    function scheduleReportPoll(loadNight) {
      if (reportPollTimer) clearTimeout(reportPollTimer);
      reportPollTimer = setTimeout(() => loadReportSummary(loadNight), 750);
    }

    async function fetchReportPage(query, onSaved) {
      const url = "/api/report/summary" + query;
      const key = "page:" + url;
      const saved = (await readReportCache([key], "pages")).get(key);
      if (saved && onSaved) onSaved(saved.body);
      const response = await AirCANnect.http.request(url, conditionalRequestOptions(saved)).catch(() => null);
      if (response?.status === 202) return {preparing: true};
      if (response?.status === 200) {
        const body = await response.json();
        void writeReportCache([{key, value: {etag: response.headers.get("ETag"), body},
          bytes: JSON.stringify(body).length * 2}], "pages");
        return {body};
      }
      if (response && response.status !== 304) {
        const error = AirCANnect.http.responseError(await response.text(), response.status);
        if (error === "storage_unavailable") throw i18n.failure("report.sd_unmounted");
        if (response.status !== 503 || error !== "storage_usb") throw i18n.failure(error);
      }
      if (!saved) throw i18n.failure("report.index_unavailable");
      return {body: saved.body, cached: response?.status !== 304};
    }

    async function loadReportTrend(id) {
      const serial = ++reportTrendRequest;
      try {
        const {body} = await fetchReportPage("?trend=" + id);
        if (serial !== reportTrendRequest || selectedReportNight()?.id !== id || !body) return;
        reportTrendEnd = id;
        reportTrendByDay = new Map(body.trend.map(n => [n.id, n]));
        updateSessionTrend(null);
        renderReportSummary();
      } catch (error) {
        if (serial === reportTrendRequest && selectedReportNight()?.id === id)
          AirCANnect.ui.message("reportMsg", i18n.error(error), false, true);
      }
    }

    async function loadReportSummary(loadNight, refreshTrend = true) {
      const request = ++reportIndexRequest;
      reportIndexNeedsNight ||= loadNight;
      const initialSnapshot = !reportSummary && AirCANnect.snapshots.read("report");
      try {
        const {body, cached, preparing} = await fetchReportPage(reportSelectedNightId ? "?night=" + reportSelectedNightId : "");
        if (request !== reportIndexRequest) return;
        if (preparing) {
          AirCANnect.ui.message("reportMsg", i18n.message("report.preparing_index"), true, true);
          scheduleReportPoll(loadNight);
          return;
        }
        if (reportCurrentNightId && reportCurrentNightId !== body.nights[0]?.id) resetReportData();
        reportSummary = body;
        const id = selectedReportNight()?.id;
        if (reportTrendEnd !== id) reportTrendByDay.clear();
        if (document.getElementById("reportCalPop")?.classList.contains("open")) loadReportCalendar();
        if (initialSnapshot && !cached) {
          const latest = AirCANnect.snapshots.read("report");
          if (latest.serial !== initialSnapshot.serial && latest.data?.oximetry_revision &&
              latest.data.oximetry_revision !== reportSummary.oximetry_revision) {
            return loadReportSummary(loadNight);
          }
        }
        if (cached) AirCANnect.ui.message(
          "reportMsg", i18n.message("report.browser_copy"), true, true);

        renderReportSummary();
        const open = reportIndexNeedsNight;
        reportIndexNeedsNight = false;
        if (!selectedReportNight()) {
          AirCANnect.ui.message("reportMsg", i18n.message("report.no_nights"), true);
          return;
        }
        if (reportViewMode === "night" && (refreshTrend || reportTrendEnd !== id)) void loadReportTrend(id);
        if (open) await loadSelectedReportNight();
      } catch (error) {
        if (request !== reportIndexRequest) return;
        reportIndexNeedsNight = false;
        AirCANnect.ui.message("reportMsg", i18n.error(error), false, true);
      }
    }

    async function refreshReportSummary(loadNight) {
      await loadReportSummary(loadNight !== false);
    }

    function reportCacheUrlNight(url) {
      try {
        return new URL(url, window.location.href).searchParams.get("night") || "";
      } catch (error) {
        return "";
      }
    }

    function invalidateReportNightCache(nightId, rebuild = true) {
      for (const key of reportResultClientCache.keys()) {
        if (reportCacheUrlNight(key) === nightId) {
          reportResultClientCache.delete(key);
        }
      }
      for (const key of reportSignalBlockCache.keys()) {
        if (rebuild && key.startsWith(nightId + ":")) {
          reportSignalBlockCache.delete(key);
        }
      }
      for (const key of reportEventClientCache.keys()) {
        if (key.startsWith(nightId + ":")) reportEventClientCache.delete(key);
      }
    }

    function retryFailedReportCharts(keys) {
      const token = reportLoadToken;
      const failed = keys.filter(key => reportBaseChartFailures.has(key));
      void runReportFetchJobs(failed.map(key => () =>
        token === reportLoadToken && ensureSignalStoreChartLoaded(key, false)), 4);

      const detail = keys.filter(key => reportRangeView?.failedCharts.has(key));
      if (reportZoom && detail.length)
        ensureSignalStoreRangeLoaded(reportZoom.start, reportZoom.end, detail);
    }

    function handleReportCompletion(data) {
      if (!data) return;
      const active = AirCANnect.pages.isActive("report");
      const waiting = reportPeriodWaiting !== null;
      if (active && waiting && reportPeriodWaiting !== reportBuildRevision(data)) loadReportPeriod();
      if (active && reportNightWaiting !== null && reportNightWaiting !== reportBuildRevision(data)) {
        void loadSelectedReportNight(true);
      }

      const ox = data.oximetry_revision;
      if (active && reportViewMode === "night" && reportSummary && ox &&
          ox !== reportSummary.oximetry_revision && ox !== reportRequestedOximetryRevision) {
        reportRequestedOximetryRevision = ox;
        const night = selectedReportNight();
        const token = reportLoadToken;
        const files = night && JSON.stringify(nightOximetryFiles(night));
        void loadReportSummary(false, false).then(() => {
          if (token !== reportLoadToken || reportViewMode !== "night" || !AirCANnect.pages.isActive("report")) return;
          const next = selectedReportNight();
          if (night?.id !== next?.id || (next && files !== JSON.stringify(nightOximetryFiles(next))))
            return loadSelectedReportNight(true);
        }).finally(() => {
          if (ox === reportRequestedOximetryRevision) reportRequestedOximetryRevision = "";
        });
      }

      if (!data.night_ticket || !data.night || data.night_ticket === reportHandledNightTicket) return;
      reportHandledNightTicket = data.night_ticket;
      const nightId = String(data.night);
      const selected = selectedReportNight();
      const selectedNightId = selected ? String(selected.id) : "";
      if (!data.success) {
        if (active && reportViewMode === "night" && nightId === selectedNightId &&
            data.error !== "cancelled") {
          const retained = data.error === REPORT_RETAINED_REASON;
          const deferred = data.error === REPORT_LOW_SPACE_REASON;
          if (retained && reportResult && reportCurrentNightId === nightId && !data.forced) return;

          AirCANnect.ui.message(
            "reportMsg", retained ? REPORT_RETAINED_NOTICE :
              reportResult && !deferred ? i18n.message("report.update_failed", {
                error: reportFailureMessage(data),
              }) : reportFailureMessage(data), retained || deferred, true);
        }
        return;
      }
      const current = nightId === reportCurrentNightId;
      const cached = current && reportResult ? reportResult :
        reportResultClientCache.get(
          "/api/report/result?night=" + encodeURIComponent(nightId))?.decoded;
      const generation = Number(data.generation) || 0;
      if (cached && generation && cached.generation > generation) return;
      if (cached && generation && cached.generation === generation && data.source_revision &&
          cached.source_revision === String(data.source_revision)) {
        if (active && current && nightId === selectedNightId && reportViewMode === "night") {
          retryFailedReportCharts(signalStoreExpandedChartKeys());
        }
        return;
      }

      const reload = active && (current ||
        (!reportResult && nightId === selectedNightId));
      invalidateReportNightCache(nightId, !!data.forced);
      if (active && reportViewMode === "period") {
        if (!waiting && nightId >= reportPeriodFirst() && nightId <= reportPeriodEnd) loadReportPeriod();
        loadReportSummary(false);
        return;
      }
      if (reload && !reportResult && reportLoadAbortController) return;
      if (current) cancelReportRequests(!data.forced);
      if (reload) loadSelectedReportNight(current && !!reportResult);
      if (active) {
        loadReportSummary(false).then(() => {
          if (!reload && !reportResult && AirCANnect.pages.isActive("report") &&
              selectedReportNight()?.id === nightId) {
            loadSelectedReportNight();
          }
        });
      }
    }

    i18n.onChange(() => {
      if (document.getElementById("reportCalPop")?.classList.contains("open")) {
        renderReportCalendar();
      }
      // Redraw only the current plot labels/readouts; keep data and controls.
      scheduleReportDraw();
    });

    AirCANnect.events.subscribe("report", handleReportCompletion);
    AirCANnect.actions.register("report.retry-chart", (_event, element) =>
      retryFailedReportCharts([element.dataset.chart]));
    AirCANnect.actions.register("report.view", (_event, element) => {
      const mode = element.dataset.value;
      if (mode === reportViewMode || !["night", "period"].includes(mode)) return;
      cancelReportRequests();
      reportViewMode = mode;
      const night = selectedReportNight();
      reportPeriodEnd = (mode === "period" && night?.oximetryOnly ? reportSummary?.latest_cpap : night?.id) || reportPeriodEnd;
      if (reportPeriodResult?.end !== reportPeriodEnd) reportPeriodResult = null;
      renderReportSummary();
      if (mode === "period") loadReportPeriod(true);
      else loadReportSummary(true);
    });
    AirCANnect.actions.register("report.period-days", (_event, element) => {
      const days = Number(element.dataset.value);
      if (![7, 30, 90, 180, 365].includes(days) || days === reportPeriodDays) return;
      cancelReportPeriodRequest();
      reportPeriodDays = days;
      reportPeriodResult = null;
      renderReportSummary();
      loadReportPeriod(true);
    });

    AirCANnect.actions.register("report.scope", (_event, element) => {
      const scope = element.dataset.value;
      if (!["night", "sessions"].includes(scope) || scope === reportSummaryScope) return;
      cancelReportPeriodRequest();
      reportSavedScope = scope;
      try {
        const key = REPORT_SCOPE_KEY + reportCurrentNightId;
        if (scope === "sessions") localStorage.setItem(key, scope);
        else localStorage.removeItem(key);
      } catch (_) {
        AirCANnect.ui.message("reportMsg", i18n.message("report.preferences_failed"), false);
      }
      reportSelectionResult = null;
      renderReportSummary();
      renderReportCharts();
      if (scope === "sessions") loadReportPeriod(true);
    });
    AirCANnect.actions.register("report.oximetry", async (_event, element) => {
      const night = selectedReportNight();
      if (!night || !reportResult) return;
      oximetryController?.abort();
      const controller = new AbortController();
      oximetryController = controller;
      const previousHiddenCount = reportHiddenSessions.size;
      oximetryPreference.set(night.id, element.value);
      try {
        await selectOximetrySource(night, reportLoadToken, controller.signal, element.value);
        if (!controller.signal.aborted) {
          renderReportSummary();
          renderReportCharts();
          if (reportSummaryScope === "sessions" && previousHiddenCount !== reportHiddenSessions.size) {
            cancelReportPeriodRequest();
            reportSelectionResult = null;
            renderReportSummary();
            loadReportPeriod();
          }
        }
      } catch (error) {
        if (!controller.signal.aborted) AirCANnect.ui.message("reportMsg", i18n.error(error), false, true);
      }
    });
    AirCANnect.actions.register("report.period-step", (_event, element) => {
      const step = Number(element.dataset.value);
      if (step !== -1 && step !== 1) return;
      cancelReportPeriodRequest();
      const end = reportDayOffset(reportPeriodEnd, step * reportPeriodDays);
      const latest = reportSummary?.latest_cpap;
      reportPeriodEnd = latest && end > latest ? latest : end;
      reportPeriodResult = null;
      renderReportSummary();
      loadReportPeriod(true);
    });
    AirCANnect.actions.register("report.open-night", (_event, element) => {
      cancelReportRequests();
      reportViewMode = "night";
      pickReportNight(element.dataset.value);
    });
    AirCANnect.actions.register("report.metric", (_event, element) => {
      const key = element.dataset.value;
      if (!reportMetricTiles.some((metric) => metric.key === key)) return;
      reportHistoryMetric = reportHistoryMetric === key ? "" : key;
      renderReportHistory();
    });
    AirCANnect.actions.register("report.close-history", () => {
      const selected = document.querySelector('#reportMetricTiles [aria-expanded="true"]');
      reportHistoryMetric = "";
      renderReportHistory();
      if (selected) selected.focus();
    });
    AirCANnect.events.subscribe("report_preferences", (data) => {
      const preserveDraft = !!reportPreferencesSavePromise;
      applyReportPreferencesSnapshot(data, preserveDraft);
    });
    AirCANnect.actions.register("report.step-night", (_event, element) =>
      stepReportNight(Number(element.dataset.value)));
    AirCANnect.actions.register("report.toggle-calendar", () =>
      toggleReportCalendar());
    AirCANnect.actions.register("report.latest", () =>
      selectLatestReportNight());
    AirCANnect.actions.register("report.step-month", (_event, element) =>
      stepReportCalMonth(Number(element.dataset.value)));
    AirCANnect.actions.register("report.zoom", (_event, element) =>
      zoomReportWindow(Number(element.dataset.value)));
    AirCANnect.actions.register("report.pan", (_event, element) =>
      panReportZoom(Number(element.dataset.value)));
    AirCANnect.actions.register("report.reset-zoom", () => resetReportZoom());
    AirCANnect.actions.register("report.clear-pin", () => setReportPin(null));
    AirCANnect.actions.register("report.configure-charts", () =>
      showReportChartOptions());
    AirCANnect.actions.register("report.reset-charts", () =>
      resetReportChartPreferences());
    AirCANnect.pages.onLoad("report", (refresh) => {
      ensureReportChartPreferences().then(() => {
        if (!AirCANnect.pages.isActive("report")) return;
        if (refresh) {
          refreshReportSummary(true);
        } else {
          loadReportSummary(true);
          scheduleReportDrawAfterReveal();
        }
      });
    });
    AirCANnect.pages.onLeave("report", () => {
      cancelReportRequests();
      ++reportIndexRequest;
      ++reportCalendarRequest;
      ++reportTrendRequest;
      clearTimeout(reportPollTimer);
      reportPollTimer = null;
      AirCANnect.ui.clearMessage("reportMsg");
    });
    window.addEventListener("resize", () => scheduleReportDraw());
    window.addEventListener("resize", renderReportHistory);
    window.addEventListener("resize", renderReportPeriodCharts);

    let reportSummary = null;
    let reportViewMode = "night";
    let reportSummaryScope = "night";
    const oximetryChannels = ["spo2","pulse","movement","pi"];
    const oximetryPreference = new Map();
    let oximetryController = null;
    let oximetryView = {source:"", files:[], options:[], series:{}, night:null};
    let reportSelectionResult = null;
    let reportPeriodDays = 30;
    let reportPeriodEnd = "";
    let reportPeriodResult = null;
    let reportPeriodController = null;
    let reportPeriodReload = false;
    let reportPeriodWaiting = null;
    let reportPollTimer = null;
    let reportLoadToken = 0;
    let reportLoadAbortController = null;
    let reportNightWaiting = null;
    let reportIndexRequest = 0;
    let reportIndexNeedsNight = false;
    let reportTrendByDay = new Map();
    let reportTrendEnd = "";
    let reportTrendRequest = 0;
    let reportCalendarPage = null;
    let reportCalendarRequest = 0;
    let reportCalendarRenderKey = "";
    let reportCacheOpening = null;
    let reportOffline = false;
    let reportResult = null;
    const reportResultClientCache = new Map();
    let reportSeries = {};
    let reportEvents = [];
    let reportHiddenSessions = new Set();
    let reportSessionTrend = null;
    const REPORT_HIDDEN_KEY = "aircannect.report.hiddenSessions.v1.";
    let reportSessionPreferenceKey = "";
    const REPORT_SCOPE_KEY = "aircannect.report.summaryScope.v1.";
    let reportSavedScope = "night";
    let reportSavedHiddenStarts = new Set();
    let reportSelectedOxi = new Set();
    let reportHiddenOxi = new Set();
    let reportDrawItems = [];
    let reportDrawPending = false;
    let reportDrawRetryCount = 0;
    let reportResizeObserver = null;
    let reportZoom = null;
    let reportBaseSeries = {};
    let reportBaseEvents = [];
    let reportSignalStore = null;
    const reportBaseLoadedCharts = new Set();
    const reportBaseChartPromises = new Map();
    const reportBaseChartFailures = new Map();
    let reportCurrentNightId = "";
    let reportCurrentRevision = "";
    let reportCurrentGeneration = 0;
    let reportHandledNightTicket = 0;
    let reportRequestedOximetryRevision = "";
    const reportSignalBlockCache = new Map();
    const reportPendingBlocks = new Map();
    const reportEventClientCache = new Map();
    let reportRangeView = null;
    let reportRangeToken = 0;
    let reportRangeAbortController = null;
    let reportHoverTime = null;
    let reportPinnedTime = null;
    let reportDrag = null;
    let reportSelectedNightId = "";
    let reportCalView = null;
    let reportPreferencesRevision = 1;
    let reportPreferencesLoaded = false;
    let reportPreferencesLoadPromise = null;
    let reportPreferencesSavePromise = null;
    let reportPreferencesSaveQueued = false;

    const SVG_NS = "http:" + "/" + "/www.w3.org/2000/svg";
    const REPORT_RESULT_CLIENT_CACHE_MAX = 8;
    const REPORT_CACHE_MAX_BYTES = 128 * 1024 * 1024;
    const REPORT_CACHE_MAX_ENTRIES = 16384;
    const REPORT_PAGE_CACHE_MAX_BYTES = 4 * 1024 * 1024;
    const REPORT_PAGE_CACHE_MAX_ENTRIES = 256;
    const REPORT_MIN_ZOOM_MS = 1000;
    const REPORT_TICK_CHAR_PX = 6.3;  // 10px monospace SVG labels.
    const REPORT_RANGE_DRAG_PX = 3;
    const REPORT_TOUCH_DRAG_PX = 12;
    const SIGNAL_STORE_BLOCK_MS = 15 * 60 * 1000;
    const SIGNAL_STORE_SESSION_BYTES = 16;
    const SIGNAL_STORE_TRACK_BYTES = 88;
    const SIGNAL_STORE_EVENT_HEADER_BYTES = 96;
    const SIGNAL_STORE_BITMAP_BYTES = 16;
    const SIGNAL_STORE_MAX_BLOCKS = 128;
    const SIGNAL_STORE_BLOCK_CACHE_MAX_BYTES = 8 * 1024 * 1024;
    const SIGNAL_STORE_BLOCK_CACHE_ENTRY_OVERHEAD = 256;
    const SIGNAL_STORE_EVENT_CACHE_MAX = 8;
    const SIGNAL_STORE_PREFETCH_BLOCKS = 2;
    const SIGNAL_STORE_MAX_TILE_BLOCKS = 32;
    const SIGNAL_STORE_TILE_MAX_BYTES = 45000;
    const SIGNAL_STORE_RAW_CURVE_MAX_SPAN_MS = 30 * 60 * 1000;
    const SIGNAL_STORE_RAW_CURVE_MAX_BYTES = 3 * 45000;
    const SIGNAL_STORE_SIGNAL_NAMES = [
      "flow",
      "inspiratory_pressure",
      "expiratory_pressure",
      "leak",
      "minute_ventilation",
      "mask_pressure",
      "inspiratory_duration",
      "respiratory_rate",
      "ie_ratio",
      "flow_limitation",
      "",
      "snore",
      "tidal_volume",
      "spo2",
      "pulse",
      "target_minute_ventilation",
      "trigger_cycle_event",
    ];
    const REPORT_RESULT_POLL_MAX_ATTEMPTS = 160;
    const REPORT_SIGNAL_POLL_MAX_ATTEMPTS = 120;
    const REPORT_POLL_DELAY_MS = 300;
    const REPORT_SSE_FALLBACK_MS = 1000;
    const REPORT_CHART_PREFERENCES_KEY = "aircannect.reportCharts.v1";
    const reportChartDefs = [
      {key: "events", title: "Event Flags", type: "events"},
      {key: "flow", title: "Flow", color: "#8b5cf6", unit: "L/min"},
      {
        key: "pressure",
        title: "Pressure",
        unit: "cmH2O",
        series: [
          {key: "inspiratory_pressure", label: "IPAP", color: "#22c55e"},
          {key: "expiratory_pressure", label: "EPAP", color: "#f97316"},
        ],
      },
      {key: "leak", title: "Leak", color: "#fb923c", unit: "L/min"},
      {
        key: "flow_limitation",
        title: "Flow Limit",
        color: "#ec4899",
        unit: "",
      },
      {
        key: "minute_ventilation",
        title: "Minute Vent",
        color: "#a78bfa",
        unit: "L/min",
      },
      {
        key: "target_minute_ventilation",
        title: "Target Minute Vent",
        color: "#facc15",
        unit: "L/min",
        optional: true,
      },
      {key: "snore", title: "Snore", color: "#38bdf8", unit: ""},
      {
        key: "tidal_volume",
        title: "Tidal Volume",
        color: "#c084fc",
        unit: "L",
      },
      {
        key: "mask_pressure",
        title: "Mask Pressure",
        color: "#22d3ee",
        unit: "cmH2O",
      },
      {
        key: "inspiratory_duration",
        title: "Insp. Duration",
        color: "#f59e0b",
        unit: "s",
      },
      {
        key: "respiratory_rate",
        title: "Resp. Rate",
        color: "#06b6d4",
        unit: "/min",
      },
      {key: "ie_ratio", title: "I:E", color: "#f43f5e", unit: ""},
      {
        key: "trigger_cycle_event",
        title: "Trigger / Cycle Event",
        color: "#2dd4bf",
        unit: "",
        optional: true,
      },
      {
        key: "spo2",
        title: "SpO2",
        color: "#22c55e",
        unit: "%",
        optional: true,
      },
      {
        key: "pulse",
        title: "Pulse",
        color: "#ef4444",
        unit: "bpm",
        optional: true,
      },
      {key:"movement", title:i18n.message("report.movement"), unit:"", color:"#38bdf8", optional:true},
      {key:"pi", title:"PI", unit:"%", color:"#fbbf24", optional:true},
    ];
    let reportChartPreferences = {
      order: reportChartDefs.map((definition) => definition.key),
      collapsed: new Set(),
      hidden: new Set(),
    };
    const REPORT_MARKER_PREFERENCES_KEY = "aircannect.report.markers.v1";
    const reportMarkersHidden = loadReportMarkerPreferences();
    const legacyReportChartPreferences = loadLegacyReportChartPreferences();

    const reportEventDefs = [
      {code: 7, key: "CSR", label: "CSR", color: "#2563eb"},
      {code: 3, key: "CA", label: "Central Apnea", color: "#d946ef"},
      {code: 4, key: "OA", label: "Obstructive Apnea", color: "#22d3ee"},
      {code: 5, key: "UA", label: "Apnea", color: "#a78bfa"},
      {code: 2, key: "H", label: "Hypopnea", color: "#fb923c"},
      {code: 6, key: "Ar", label: "Arousal", color: "#cbd5e1"},
    ];
    const reportEventCountFields = [
      {key: "CA", field: "ca_count"},
      {key: "OA", field: "oa_count"},
      {key: "UA", field: "ua_count"},
      {key: "H", field: "hypopnea_count"},
      {key: "Ar", field: "arousal_count"},
    ];
})();
