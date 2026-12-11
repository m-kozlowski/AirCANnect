(() => {
    "use strict";

    const i18n = AirCANnect.i18n;

    let otaData = null;
    let fileUpload = null;
    let lastOtaEventId = "";
    const resmedOtaRate = {
      phase: "",
      total: 0,
      bytes: 0,
      time: 0,
      bps: 0,
    };
    let resmedOtaData = null;
    let resmedRepositoryCatalogRevision = 0;
    let resmedRepositoryLoadGeneration = 0;
    let resmedRepositoryLoaded = false;
    let resmedDirectUploadBusy = false;
    let resmedUploadOperation = null;
    let resmedCanAvailable = true;
    let resmedTransportChosen = false;
    let resmedKeyBusy = false;
    let resmedKeySaving = false;

    let otaReloadTimer = null;

    function scheduleOtaReload() {
      if (otaReloadTimer ||
          (location.protocol !== "http:" && location.protocol !== "https:")) {
        return;
      }

      const started = Date.now();
      const path = location.pathname || "/";
      const check = async () => {
        try {
          const response = await AirCANnect.http.request(path, {cache: "no-store"});
          if (response.ok) {
            location.reload();
            return;
          }
        } catch (error) {}

        if (Date.now() - started < 120000) {
          otaReloadTimer = setTimeout(check, 2000);
        } else {
          otaReloadTimer = null;
        }
      };

      otaReloadTimer = setTimeout(check, 6000);
    }

    function applyOtaSnapshot(data) {
      otaData = data;
      observeFileUpload(data);
      renderOta(data);
      return data;
    }

    function observeFileUpload(data) {
      if (!fileUpload) return;

      const target = fileUpload.partition;
      if (target && data.running_partition === target) {
        fileUpload = null;
        location.reload();
        return;
      }

      if (data.http_ready && data.method === "http" && data.partition === target) {
        fileUpload = null;
        AirCANnect.ui.message("otaMsg", i18n.message("ota.restarting"), true, true);
        scheduleOtaReload();
        return;
      }

      if (data.method === "idle" && data.last_error) {
        fileUpload = null;
        AirCANnect.ui.message("otaMsg", i18n.message("ota.failed", {
          error: i18n.error(data.last_error),
        }), false, true);
      }
    }

    function waitForOtaSnapshot(predicate, afterSerial, timeoutMs,
                                timeoutMessage) {
      return AirCANnect.snapshots.wait(
        "ota", predicate, afterSerial, timeoutMs, timeoutMessage);
    }

    async function loadEspOta({prepareTimedOut = false, quiet = false} = {}) {
      try {
        const eventSerial = AirCANnect.snapshots.read("ota").serial;
        const query = prepareTimedOut ? "?" + new URLSearchParams({
          prepare_timeout_event: lastOtaEventId || "0",
          events_state: AirCANnect.events.readyState(),
        }) : "";
        const response = await AirCANnect.http.requestOk("/api/ota" + query);
        const data = await response.json();
        if (AirCANnect.snapshots.read("ota").serial === eventSerial) {
          AirCANnect.snapshots.publish("ota", data);
        }
      } catch (error) {
        if (!quiet && !fileUpload && !otaReloadTimer) {
          AirCANnect.ui.message("otaMsg", i18n.error(error), false);
        }
      }
    }

    async function loadResmedOta(refreshRepository) {
      try {
        const resmedEventSerial =
          AirCANnect.snapshots.read("resmed_ota").serial;
        const resmedResponse = await AirCANnect.http.requestOk("/api/resmed-ota");
        const resmedData = await resmedResponse.json();
        if (AirCANnect.snapshots.read("resmed_ota").serial ===
            resmedEventSerial) {
          AirCANnect.snapshots.publish("resmed_ota", resmedData);
        }
        loadResmedRepository(!!refreshRepository);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.error(error), false);
      }
    }

    function loadOta() {
      loadEspOta();
      loadResmedOta(true);
    }

    function renderOta(data) {
      AirCANnect.ui.text("otaVersion", data.version || "--");
      const active = data.http_prepare_pending || data.http_prepared ||
        data.http_active || data.http_ready || data.url_active ||
        data.update_check_active || data.reboot_pending ||
        data.method === "http" || data.method === "http_prepare" ||
        data.method === "url";

      let latest = "--";
      if (!data.update_check_enabled) {
        latest = i18n.message("ota.checks_disabled");
      } else if (data.update_check_active) {
        latest = i18n.message("ota.checking");
      } else if (data.update_check_pending) {
        latest = i18n.message("ota.check_queued");
      } else if (data.update_version) {
        latest = i18n.message(data.update_available ? "ota.version_available" : "ota.version_current", {version: data.update_version});
      }
      AirCANnect.ui.text("otaLatest", latest);

      const check = document.getElementById("otaCheckUpdate");
      if (check) {
        check.disabled = !data.update_check_enabled ||
          data.update_check_active || data.update_check_pending || active;
      }

      const installUpdate = document.getElementById("otaInstallUpdate");
      if (installUpdate) {
        installUpdate.hidden = !data.update_available;
        i18n.text(installUpdate, data.update_version
          ? i18n.message("ota.install_version", {version: data.update_version})
          : i18n.message("ui.install.update"));
        installUpdate.disabled = !data.update_installable || active;
      }

      const releaseNotes = document.getElementById("otaReleaseNotes");
      if (releaseNotes) {
        releaseNotes.hidden = !data.update_available ||
          !data.update_release_notes_available;
      }

      const install = document.getElementById("otaInstall");
      if (install) {
        install.disabled = active || !!otaReloadTimer || !!(fileUpload && !fileUpload.responseLost);
      }

      const progress = document.getElementById("otaUploadProgress");
      const bar = document.getElementById("otaUploadBar");
      const transfer = data.http_prepare_pending || data.http_prepared ||
        data.http_active || data.http_ready || data.url_active;
      if (progress && bar) {
        progress.style.display = transfer ? "block" : "none";
        bar.style.width = (transfer ? Math.min(100, data.progress || 0) : 0) + "%";
      }

      if (!transfer && !(data.bytes || data.progress)) {
        AirCANnect.ui.text("otaProgress", "--");
        return;
      }
      if (data.url_active && !data.total_size && !data.wire_total_size) {
        AirCANnect.ui.text("otaProgress", i18n.message("ota.resolving"));
        return;
      }
      if (data.http_prepare_pending) {
        const size = data.total_size || data.wire_total_size || 0;
        AirCANnect.ui.text("otaProgress", i18n.message("ota.preparing_size", {size: AirCANnect.i18n.bytes(size)}));
        return;
      }
      if (data.http_prepared && !data.http_active) {
        const size = data.total_size || data.wire_total_size || 0;
        AirCANnect.ui.text("otaProgress", i18n.message("ota.ready_size", {size: AirCANnect.i18n.bytes(size)}));
        return;
      }
      let text;
      if (data.encoding === "zlib" && data.wire_total_size) {
        text = i18n.message("ota.progress_size", {percent: data.progress || 0, wire: AirCANnect.i18n.bytes(data.wire_bytes || 0), raw: AirCANnect.i18n.bytes(data.bytes || 0)});
      } else {
        text = i18n.join([data.progress || 0, "% / ", i18n.bytes(data.bytes || 0)]);
      }
      AirCANnect.ui.text("otaProgress", text);
    }

    async function otaCheckForUpdates() {
      const button = document.getElementById("otaCheckUpdate");
      if (button) button.disabled = true;
      AirCANnect.ui.message("otaUpdateMsg", i18n.message("ota.checking_updates"), true, true);

      let data = null;
      try {
        const eventSerial = AirCANnect.snapshots.read("ota").serial;
        const response = await AirCANnect.http.request("/api/ota/check", {method: "POST"});
        data = await response.json();
        renderOta(data);
        if (!response.ok) {
          throw i18n.failure(data.update_error || i18n.message("ota.check_rejected"));
        }

        const started = Date.now();
        if (data.update_check_pending && !data.update_check_active) {
          const startedData = await waitForOtaSnapshot(
            (next) => next.update_check_active ||
              !next.update_check_pending,
            eventSerial, 10000, "");
          if (!startedData) {
            AirCANnect.ui.message("otaUpdateMsg",
              i18n.message("ota.check_deferred"),
              true, true);
            return;
          }
          data = startedData;
        }
        if (data.update_check_pending || data.update_check_active) {
          data = await waitForOtaSnapshot(
            (next) => !next.update_check_pending &&
              !next.update_check_active,
            eventSerial, Math.max(1, 60000 - (Date.now() - started)),
            i18n.message("ota.check_timeout"));
        }

        if (data.update_error) throw i18n.failure(data.update_error);
        if (data.update_available) {
          AirCANnect.ui.message("otaUpdateMsg",
            i18n.message("ota.available", {version: data.update_version}), true);
        } else {
          AirCANnect.ui.message("otaUpdateMsg", i18n.message("ota.current"), true);
        }
      } catch (error) {
        AirCANnect.ui.message("otaUpdateMsg", i18n.error(error), false);
      } finally {
        if (button) {
          button.disabled = !data || !data.update_check_enabled ||
            data.update_check_pending || data.update_check_active;
        }
      }
    }

    function appendReleaseNotesInline(parent, value) {
      const token = /(\*\*[^*]+\*\*|`[^`]+`)/g;
      let offset = 0;
      let match;
      while ((match = token.exec(value)) !== null) {
        parent.append(document.createTextNode(value.slice(offset, match.index)));

        const element = document.createElement(
          match[0][0] === "`" ? "code" : "strong");
        const trim = match[0][0] === "`" ? 1 : 2;
        i18n.text(element, match[0].slice(trim, -trim));
        parent.append(element);
        offset = token.lastIndex;
      }
      parent.append(document.createTextNode(value.slice(offset)));
    }

    function renderReleaseNotesMarkdown(container, markdown) {
      i18n.text(container, "");
      const lines = markdown.replace(/\r\n?/g, "\n").split("\n");
      const paragraph = [];
      let list = null;
      let listItem = null;
      let code = null;

      const flushParagraph = () => {
        if (!paragraph.length) return;

        const parent = listItem || container;
        const element = listItem && !listItem.hasChildNodes()
          ? listItem : document.createElement("p");

        appendReleaseNotesInline(element, paragraph.join(" "));
        if (element !== parent) parent.append(element);
        paragraph.length = 0;
      };

      const closeBlock = () => {
        flushParagraph();
        list = null;
        listItem = null;
      };

      const appendCode = () => {
        const pre = document.createElement("pre");
        const element = document.createElement("code");
        i18n.text(element, code.join("\n"));
        pre.append(element);
        container.append(pre);
        code = null;
      };

      for (const line of lines) {
        if (code !== null) {
          if (line.startsWith("```")) appendCode();
          else code.push(line);
          continue;
        }
        if (line.startsWith("```")) {
          closeBlock();
          code = [];
          continue;
        }

        const heading = line.match(/^(#{1,6})\s+(.+)$/);
        if (heading) {
          closeBlock();
          const element = document.createElement("h" + heading[1].length);
          appendReleaseNotesInline(element, heading[2]);
          container.append(element);
          continue;
        }

        const item = line.match(/^-\s+(.+)$/);
        if (item) {
          flushParagraph();
          if (!list) {
            list = document.createElement("ul");
            container.append(list);
          }
          listItem = document.createElement("li");
          paragraph.push(item[1]);
          list.append(listItem);
          continue;
        }

        if (!line.trim()) {
          flushParagraph();
          continue;
        }

        if (listItem && !paragraph.length && !/^\s{2,}\S/.test(line)) closeBlock();
        paragraph.push(line.trim());
      }

      flushParagraph();
      if (code !== null) appendCode();
      if (!container.childNodes.length) {
        i18n.text(container, i18n.message("ota.no_notes"));
      }
    }

    async function otaShowReleaseNotes() {
      const dialog = document.getElementById("otaReleaseNotesDialog");
      const title = document.getElementById("otaReleaseNotesTitle");
      const text = document.getElementById("otaReleaseNotesText");
      if (!dialog || !title || !text) return;

      i18n.text(title, otaData && otaData.update_version
        ? i18n.message("ota.notes_version", {version: otaData.update_version})
        : i18n.message("ui.release.notes"));
      i18n.text(text, i18n.message("ui.loading.progress"));
      if (!dialog.open) dialog.showModal();

      try {
        const response = await AirCANnect.http.requestOk(
          "/api/ota/release-notes", {cache: "no-store"});
        renderReleaseNotesMarkdown(text, await response.text());
      } catch (error) {
        i18n.text(text, i18n.message("ota.notes_failed", {error: i18n.error(error)}));
      }
    }

    function otaSourceChanged(source) {
      const urlInput = document.getElementById("otaUrl");
      const fileInput = document.getElementById("otaFile");

      if (source === "url" && urlInput.value.trim()) {
        fileInput.value = "";
      } else if (source === "file" && fileInput.files.length) {
        urlInput.value = "";
      }
    }

    function otaUrlQuery(url) {
      let parsed;
      try {
        parsed = new URL(url);
      } catch (error) {
        throw i18n.failure("ota.url_invalid");
      }
      if (parsed.protocol !== "http:" && parsed.protocol !== "https:") {
        throw i18n.failure("ota.url_scheme");
      }

      return new URLSearchParams({url}).toString();
    }

    async function otaRunUrlUpdate(endpoint, messageId) {
      const eventSerial = AirCANnect.snapshots.read("ota").serial;
      const response = await AirCANnect.http.request(endpoint, {method: "POST"});
      let data = await response.json();
      renderOta(data);
      if (!response.ok) {
        throw i18n.failure(data.last_error || data.error || i18n.message("ota.url_rejected"));
      }

      data = await waitForOtaSnapshot(
        (next) => next.reboot_pending || next.http_ready ||
          (!!next.last_error && !next.url_active),
        eventSerial, 15 * 60 * 1000, i18n.message("ota.url_timeout"));
      if (data.last_error && !data.url_active && !data.reboot_pending) {
        throw i18n.failure(data.last_error);
      }

      AirCANnect.ui.message(messageId, i18n.message("ota.restarting"), true, true);
      scheduleOtaReload();
      return true;
    }

    async function otaInstallFromUrl(url) {
      const query = otaUrlQuery(url);
      AirCANnect.ui.message("otaMsg", i18n.message("ota.url_starting"), true, true);
      return otaRunUrlUpdate("/api/ota/url?" + query, "otaMsg");
    }

    async function otaInstallAvailableUpdate() {
      const button = document.getElementById("otaInstallUpdate");
      if (button) button.disabled = true;
      AirCANnect.ui.message("otaUpdateMsg", i18n.message("ota.release_starting"), true, true);

      let restarting = false;
      try {
        restarting = await otaRunUrlUpdate(
          "/api/ota/install-update", "otaUpdateMsg");
      } catch (error) {
        AirCANnect.ui.message("otaUpdateMsg", i18n.message("ota.failed", {error: i18n.error(error)}), false, true);
        loadEspOta();
      } finally {
        if (button && !restarting) button.disabled = false;
      }
    }

    function otaUploadQuery(plan) {
      const params = new URLSearchParams();
      params.set("encoding", "auto");
      params.set("wire_size", String(plan.wireSize));
      return params.toString();
    }

    function otaUploadPlan(file) {
      return {wireSize: file.size};
    }

    async function prepareOtaUpload(plan) {
      lastOtaEventId = "";
      const eventSerial = AirCANnect.snapshots.read("ota").serial;
      const prepareResponse = await AirCANnect.http.requestOk("/api/ota/prepare?" +
        otaUploadQuery(plan), {method: "POST"});
      let data = await prepareResponse.json();
      renderOta(data);
      if (!prepareResponse.ok) {
        throw i18n.failure(data.last_error || data.error ||
          i18n.message("ota.prepare_rejected"));
      }

      if (!data.http_prepared) {
        data = await waitForOtaSnapshot(
          (next) => next.http_prepared || !!next.last_error ||
            !next.http_prepare_pending,
          eventSerial, 65000, i18n.message("ota.prepare_timeout"));
      }
      if (data.last_error) throw i18n.failure(data.last_error);
      if (!data.http_prepared) throw i18n.failure("ota.prepare_not_started");
      return data;
    }

    async function otaInstallFromFile(file) {
      const plan = otaUploadPlan(file);

      AirCANnect.ui.message("otaMsg", i18n.message("ota.preparing"), true, true);
      const prepared = await prepareOtaUpload(plan);
      AirCANnect.ui.message("otaMsg", i18n.message("ota.uploading_progress"), true, true);

      const form = new FormData();
      form.append("firmware", file);

      const attempt = {partition: prepared.partition, responseLost: false};
      fileUpload = attempt;
      let result, data;
      try {
        result = await AirCANnect.http.upload("/api/ota/upload?" + otaUploadQuery(plan), form);
        data = JSON.parse(result.responseText);
      } catch {
        // The device can reboot before the final HTTP response reaches us.
      }

      if (fileUpload !== attempt) return; // A status event already supplied the result.
      if (result && result.status >= 400 && result.status < 500) {
        fileUpload = null;
        throw i18n.failure(data?.last_error || data?.error || result.statusText);
      }
      if (data?.http_ready) {
        applyOtaSnapshot(data);
        if (!fileUpload) return;
      }

      attempt.responseLost = true;
      AirCANnect.ui.message("otaMsg", i18n.message("ota.upload_unconfirmed"), null, true);
      await loadEspOta({quiet: true});
    }

    async function otaInstall() {
      const url = document.getElementById("otaUrl").value.trim();
      const file = document.getElementById("otaFile").files[0];

      if (!url && !file) {
        AirCANnect.ui.message("otaMsg", i18n.message("ota.choose_source"), false);
        return;
      }
      if (url && file) {
        AirCANnect.ui.message("otaMsg", i18n.message("ota.one_source"), false);
        return;
      }

      const button = document.getElementById("otaInstall");
      const progress = document.getElementById("otaUploadProgress");
      const bar = document.getElementById("otaUploadBar");
      button.disabled = true;
      progress.style.display = "block";
      bar.style.width = "0%";
      AirCANnect.ui.text("otaProgress", "--");

      fileUpload = null;
      try {
        if (file) await otaInstallFromFile(file);
        else await otaInstallFromUrl(url);
      } catch (error) {
        AirCANnect.ui.message("otaMsg", i18n.message("ota.failed", {error: i18n.error(error)}), false, true);
        loadEspOta({prepareTimedOut: error?.ui?.key === "ota.prepare_timeout", quiet: true});
      } finally {
        if (!fileUpload && !otaReloadTimer) button.disabled = false;
      }
    }

    function resmedOtaDisplayPhase(data) {
      const phase = data.phase || "";
      if (data.transport === "service" &&
          (phase === "erasing" || phase === "uploading")) {
        return "programming";
      }
      return phase;
    }

    function applyResmedOtaSnapshot(data) {
      resmedOtaData = data;
      renderResmedOta(data);
      return data;
    }

    function resmedOtaError(data) {
      if (data.phase === "error") {
        return data.last_error || i18n.message("ota.resmed_failed");
      }
      if (data.prepare_state === "error" ||
          data.prepare_state === "cancelled") {
        return data.prepare_error || i18n.message("ota.image_failed");
      }
      return "";
    }

    function waitForResmedOtaSnapshot(predicate, afterSerial, timeoutMs,
                                      timeoutMessage) {
      return AirCANnect.snapshots.wait(
        "resmed_ota", predicate, afterSerial, timeoutMs, timeoutMessage);
    }

    function resmedOtaDumpSavedText(data) {
      const path = String(data.output_path || "");
      const filename = String(data.filename || path.split("/").pop() || "");
      return i18n.message("ota.dump_saved", {filename: filename ? ": " + filename : ""});
    }

    function resmedOtaStatusText(data) {
      const phase = resmedOtaDisplayPhase(data);
      const target = data.target && data.target !== "ABC" ? " " + data.target : "";
      const prepareTarget = data.prepare_target ? " " + data.prepare_target : "";
      if (data.prepare_state === "queued") return i18n.message("ota.prepare_queued");
      if (data.prepare_state === "inspecting") {
        return i18n.message("ota.inspecting", {target: prepareTarget});
      }
      if (data.prepare_state === "converting") {
        return i18n.message("ota.building_abc", {target: prepareTarget});
      }
      if (data.prepare_state === "publishing") return i18n.message("ota.saving_abc");
      if (phase === "reading_identity") return i18n.message("ota.reading_identity");
      if (phase === "checking_storage") return i18n.message("ota.checking_repository");
      if (phase === "opening") return i18n.message("ota.opening", {target});
      if (phase === "entering_service") return i18n.message("ota.entering_service");
      if (phase === "dumping") return i18n.message(data.operation === "read_ota_key" ?
        "ota.key_reading" : "ota.reading_firmware");
      if (phase === "publishing") return data.operation === "dump" ?
        i18n.message("ota.saving_dump") : i18n.message("ota.publishing");
      if (phase === "bootloader_required") {
        return i18n.message("ota.bootloader_required");
      }
      if (phase === "preparing_bootloader") {
        return i18n.message("ota.preparing_bootloader");
      }
      if (phase === "programming") return i18n.message("ota.programming", {target});
      if (phase === "probing_apply") return i18n.message("ota.permissions");
      if (phase === "initiating") return i18n.message("ota.device_upload", {target});
      if (phase === "ready" || phase === "uploading") {
        return data.transport === "service" ?
          i18n.message("ota.programming", {target}) : i18n.message("ota.sending_resmed", {target});
      }
      if (phase === "uploaded" || phase === "checking") {
        return i18n.message("ota.verifying_resmed");
      }
      if (phase === "verified") return i18n.message("ota.verified");
      if (phase === "applying") return i18n.message("ota.installing");
      if (phase === "resetting") return i18n.message("ota.restarting_resmed");
      if (phase === "complete") return resmedOtaCompleteText(data);
      if (phase === "error") return data.last_error || i18n.message("ota.resmed_failed");
      return phase || "--";
    }

    function resmedOtaTransferActive(data) {
      const phase = resmedOtaDisplayPhase(data);
      return phase === "programming" || phase === "ready" ||
        phase === "uploading" || phase === "dumping";
    }

    function resetResmedOtaRate(data, now, bytes, total) {
      resmedOtaRate.phase = resmedOtaDisplayPhase(data);
      resmedOtaRate.total = total || 0;
      resmedOtaRate.bytes = bytes || 0;
      resmedOtaRate.time = now || performance.now();
      resmedOtaRate.bps = 0;
    }

    function resmedOtaRateText(data) {
      const now = performance.now();
      const bytes = Number(data.uploaded_bytes || 0);
      const total = Number(data.total_size || 0);
      if (!resmedOtaTransferActive(data) || total <= 0) {
        resetResmedOtaRate(data, now, bytes, total);
        return "";
      }

      if (resmedOtaRate.phase !== resmedOtaDisplayPhase(data) ||
          resmedOtaRate.total !== total ||
          bytes < resmedOtaRate.bytes) {
        resetResmedOtaRate(data, now, bytes, total);
        return "";
      }

      const elapsed = (now - resmedOtaRate.time) / 1000;
      if (bytes > resmedOtaRate.bytes && elapsed > 0) {
        const sample = (bytes - resmedOtaRate.bytes) / elapsed;
        resmedOtaRate.bps =
          resmedOtaRate.bps ? (resmedOtaRate.bps * 0.7 + sample * 0.3) : sample;
        resmedOtaRate.bytes = bytes;
        resmedOtaRate.time = now;
      }

      if (!resmedOtaRate.bps) return "";
      const remaining = Math.max(0, total - bytes);
      const eta = AirCANnect.format.duration(remaining / resmedOtaRate.bps);
      return i18n.join([i18n.bytes(resmedOtaRate.bps), "/s", eta ? " ETA " + eta : ""]);
    }

    function renderResmedOta(data) {
      resmedCanAvailable = data.can_available !== false;
      const transport = document.getElementById("resmedOtaTransport");
      if (transport) {
        transport.disabled = data.active || resmedDirectUploadBusy;
        if (!resmedTransportChosen && !transport.disabled) {
          transport.value = data.can_available === true && data.fgbl_service_reported === true
            ? "service" : "rpc";
        }
      }

      const installAvailable = resmedOtaInstallAvailable();
      document.querySelectorAll(".resmed-repository-actions .primary")
        .forEach((button) => {
          button.disabled = !installAvailable;
          i18n.text(button, installAvailable ? "" :
            i18n.message("ota.can_required"), "title");
        });

      const rateText = resmedOtaRateText(data);
      const displayPhase = resmedOtaDisplayPhase(data);
      const stateText = data.waiting && displayPhase !== "programming" ? i18n.message("ota.waiting", {state: resmedOtaStatusText(data)}) : resmedOtaStatusText(data);
      const progressValue = data.prepare_active ?
        Number(data.prepare_progress || 0) : Number(data.progress || 0);
      const progressText = i18n.join([progressValue, "%",
        ...(rateText ? [" ", rateText] : [])]);
      AirCANnect.ui.text("resmedOtaState", stateText);
      AirCANnect.ui.text("resmedOtaProgress", progressText);
      AirCANnect.ui.text("resmedOtaHash", data.computed_sha256 || data.expected_sha256 || "--");

      const cancel = document.getElementById("resmedOtaCancelBtn");
      if (cancel) {
        const cancellable = (data.active || resmedDirectUploadBusy) &&
          data.phase !== "applying";
        cancel.style.display = cancellable ? "" : "none";
        cancel.disabled = !cancellable;
      }

      const install = document.getElementById("resmedOtaInstallBtn");
      if (install) {
        install.disabled = !installAvailable || data.active ||
          resmedDirectUploadBusy;
      }

      const dump = document.getElementById("resmedOtaDumpBtn");
      if (dump) {
        dump.disabled = !resmedCanAvailable || data.active ||
          resmedDirectUploadBusy;
      }

      const keyRead = document.getElementById("resmedOtaKeyReadBtn");
      if (keyRead) {
        keyRead.disabled = !resmedCanAvailable || data.active ||
          resmedDirectUploadBusy || resmedKeyBusy || resmedKeySaving;
      }

      const dumpConfirm = document.getElementById("resmedOtaDumpConfirmBtn");
      if (dumpConfirm) {
        dumpConfirm.hidden = !data.confirmation_required;
        dumpConfirm.disabled = !data.confirmation_required ||
          !data.recovery_available;
      }
      const target = document.getElementById("resmedOtaTarget");
      if (target) {
        target.disabled = data.active || resmedDirectUploadBusy;
      }

      const progress = document.getElementById("resmedOtaUploadProgress");
      const bar = document.getElementById("resmedOtaUploadBar");
      progress.style.display =
        data.active || resmedDirectUploadBusy || data.phase === "complete" ||
          data.phase === "verified" ?
          "block" : "none";
      bar.style.width = progressValue + "%";
      if (data.confirmation_required) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.bootloader_found"), false, true);
      } else if (data.prepare_error || data.last_error) {
        AirCANnect.ui.message("resmedOtaMsg", data.prepare_error || data.last_error,
          false, true);
      } else if (!installAvailable) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.can_required"),
          false, true);
      } else if (data.phase === "verified") {
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.verified"), true, true);
      } else if (data.phase === "complete") {
        AirCANnect.ui.message("resmedOtaMsg", resmedOtaCompleteText(data), true, true);
      } else if (data.active) {
        AirCANnect.ui.message("resmedOtaMsg", stateText, true, true);
      }
    }

    function resmedRepositoryUploadProgress(name, committed, total,
                                             fileIndex, fileCount) {
      AirCANnect.ui.uploadProgress(
        "resmedRepositoryUpload", name, committed, total,
        fileIndex, fileCount);
    }

    function setResmedRepositoryUploadBusy(busy) {
      const progress = document.getElementById(
        "resmedRepositoryUploadProgress");
      const add = document.getElementById("resmedRepositoryAddBtn");
      if (progress) progress.hidden = !busy;
      if (add) add.disabled = !!busy;
    }

    function renderResmedRepositoryStatus(data) {
      AirCANnect.ui.text("resmedRepositoryPath", data.directory ||
        "/aircannect/resmed-firmware");

      const refresh = document.getElementById("resmedRepositoryRefreshBtn");
      if (refresh) {
        refresh.disabled = !!data.refresh_pending ||
          ["preparing", "scanning", "inspecting", "storing_bootloader",
           "removing"].includes(data.state);
      }

      if (data.error) {
        AirCANnect.ui.message("resmedRepositoryMsg", data.error, false, true);
      }
    }

    async function resmedRepositoryDownload(path) {
      AirCANnect.ui.message(
        "resmedRepositoryMsg", i18n.message("storage.prepare_download"), true, false);
      try {
        await AirCANnect.files.download(path);
        AirCANnect.ui.message(
          "resmedRepositoryMsg", i18n.message("storage.download_started"), true, false);
      } catch (error) {
        AirCANnect.ui.message(
          "resmedRepositoryMsg", i18n.error(error), false, true);
      }
    }

    function renderResmedRepository(data) {
      renderResmedRepositoryStatus(data);
      resmedRepositoryCatalogRevision = Number(data.revision) || 0;
      resmedRepositoryLoaded = true;

      const list = document.getElementById("resmedRepositoryList");
      if (!list) return;
      i18n.text(list, "");

      const entries = Array.isArray(data.entries) ? data.entries : [];
      if (!entries.length) {
        const empty = document.createElement("div");
        empty.className = "storage-empty";
        i18n.text(empty, data.error ||
          (data.refresh_pending ? i18n.message("ota.refreshing") : i18n.message("ota.no_images")));
        list.appendChild(empty);
      }

      entries.forEach((entry) => {
        const row = document.createElement("div");
        row.className = "storage-entry";

        const marker = document.createElement("span");
        i18n.text(marker, entry.kind_hint === "abc" ? "ABC" :
          entry.kind_hint === "raw" ? "RAW" : "?");
        marker.className = "storage-meta";

        const details = document.createElement("div");
        const name = document.createElement("div");
        name.className = "storage-name";
        i18n.text(name, entry.name || entry.path || "--");
        name.tabIndex = 0;
        name.onclick = () => resmedRepositoryDownload(entry.path);
        name.onkeydown = (event) => {
          if (event.key === "Enter" || event.key === " ") {
            event.preventDefault();
            resmedRepositoryDownload(entry.path);
          }
        };
        const meta = document.createElement("div");
        meta.className = "storage-meta";
        i18n.text(meta, i18n.join([i18n.bytes(entry.size),
          (AirCANnect.format.modified(entry.modified) ?
            " / " + AirCANnect.format.modified(entry.modified) : "")]));
        details.appendChild(name);
        details.appendChild(meta);

        const actions = document.createElement("div");
        actions.className = "resmed-repository-actions";
        const install = document.createElement("button");
        install.className = "btn primary";
        i18n.text(install, i18n.message("ui.install"));
        install.disabled = !resmedOtaInstallAvailable();
        i18n.text(install, resmedOtaInstallAvailable() ? "" :
          i18n.message("ota.can_required"), "title");
        install.onclick = () => resmedRepositoryInstall(
          entry.path, entry.name || entry.path);
        actions.appendChild(install);

        const rename = document.createElement("button");
        rename.className = "btn";
        i18n.text(rename, i18n.message("storage.rename"));
        rename.onclick = () => resmedRepositoryRename(entry.path,
          entry.name || entry.path);
        actions.appendChild(rename);

        const remove = document.createElement("button");
        remove.className = "btn danger";
        i18n.text(remove, i18n.message("ui.remove"));
        remove.onclick = () => resmedRepositoryRemove(entry.path,
          entry.name || entry.path);
        actions.appendChild(remove);

        row.appendChild(marker);
        row.appendChild(details);
        row.appendChild(actions);
        list.appendChild(row);
      });

    }

    async function fetchResmedRepository(refresh) {
      const entries = [];
      let offset = 0;
      let result = null;
      for (let page = 0; page < 4; page++) {
        const url = "/api/resmed-ota/repository?offset=" + offset +
          "&limit=128" + (refresh && page === 0 ? "&refresh=1" : "");
        const response = await AirCANnect.http.request(url, {cache: "no-store"});
        const data = await response.json();
        if (!response.ok && response.status !== 202) {
          throw i18n.failure(data.error || ("HTTP " + response.status));
        }
        if (!result) result = data;
        if (Array.isArray(data.entries)) entries.push(...data.entries);
        if (!data.more) break;
        offset += Number(data.count) || 0;
        if (!Number(data.count)) break;
      }
      result = result || {};
      result.entries = entries;
      return result;
    }

    async function loadResmedRepository(refresh) {
      const generation = ++resmedRepositoryLoadGeneration;

      try {
        const data = await fetchResmedRepository(!!refresh);
        if (generation !== resmedRepositoryLoadGeneration) return;
        renderResmedRepository(data);
      } catch (error) {
        if (generation !== resmedRepositoryLoadGeneration) return;
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.error(error), false, true);
      }
    }

    function resmedRepositoryChooseFiles() {
      if (resmedUploadOperation) return;
      const input = document.getElementById("resmedRepositoryInput");
      if (input) input.click();
    }

    function resmedRepositoryFilesSelected(input) {
      const files = input && input.files ? Array.from(input.files) : [];
      if (input) input.value = "";
      if (!files.length || resmedUploadOperation) return;
      resmedRepositoryUploadQueue(files);
    }

    async function resmedRepositoryUploadQueue(files) {
      const operation = AirCANnect.uploads.begin();
      if (!operation) {
        AirCANnect.ui.message(
          "resmedRepositoryMsg", i18n.message("storage.upload_busy"),
          false, true);
        return;
      }

      resmedUploadOperation = operation;
      setResmedRepositoryUploadBusy(true);
      let uploaded = 0;
      try {
        for (let index = 0; index < files.length; index++) {
          if (operation.cancelled) break;
          const file = files[index];
          resmedRepositoryUploadProgress(file.name, 0, file.size,
            index, files.length);
          if (await operation.file(file, "/aircannect/resmed-firmware", {
              fileIndex: index,
              fileCount: files.length,
              progress: resmedRepositoryUploadProgress,
            })) {
            uploaded++;
          }
        }

        if (operation.cancelled) {
          AirCANnect.ui.message("resmedRepositoryMsg", i18n.message("storage.upload_cancelled"), true, false);
        } else {
          AirCANnect.ui.message("resmedRepositoryMsg", i18n.message("ota.images_added", {count: uploaded}), true, false);
        }
        await loadResmedRepository(true);
      } catch (error) {
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.error(error), false, true);
      } finally {
        operation.close();
        if (resmedUploadOperation === operation) resmedUploadOperation = null;
        setResmedRepositoryUploadBusy(false);
      }
    }

    async function resmedRepositoryCancelUpload() {
      const operation = resmedUploadOperation;
      if (!operation) return;

      try {
        await operation.cancel();
      } catch (_) {}
    }

    async function resmedRepositoryRemove(path, name) {
      if (!confirm(i18n.t("ota.remove_confirm", {name}))) {
        return;
      }

      try {
        const response = await AirCANnect.http.request("/api/resmed-ota/repository/remove", {
          method: "POST",
          headers: {"Content-Type": "application/json"},
          body: JSON.stringify({path}),
        });
        const data = await response.json();
        if (!response.ok) throw i18n.failure(data.error || i18n.message("ota.remove_failed"));
      } catch (error) {
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.error(error), false, true);
      }
    }

    async function resmedRepositoryRename(path, currentName) {
      try {
        const slash = path.lastIndexOf("/");
        const base = slash > 0 ? path.slice(0, slash) : "/";
        const name = slash >= 0 ? path.slice(slash + 1) : currentName;
        const renamed = await AirCANnect.files.rename(
          base, name, i18n.message("ota.rename_image"));
        if (!renamed) return;

        AirCANnect.ui.message("resmedRepositoryMsg", i18n.message("storage.renamed", {name: currentName, renamed}), true, true);
        await loadResmedRepository(true);
      } catch (error) {
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.error(error), false, true);
      }
    }

    function selectedResmedOtaTarget() {
      const select = document.getElementById("resmedOtaTarget");
      return select && select.value ? select.value : "APCX";
    }

    function selectedResmedOtaTransport() {
      const select = document.getElementById("resmedOtaTransport");
      return select && select.value ? select.value : "rpc";
    }

    function resmedOtaInstallAvailable() {
      return selectedResmedOtaTransport() !== "service" ||
        resmedCanAvailable;
    }

    function confirmResmedOtaTarget(target, name) {
      if (target === "FGBL") {
        return confirm(i18n.t("ota.bootloader_confirm", {name}));
      }
      if (target === "FGCB") {
        return confirm(i18n.t("ota.flash_confirm", {name}));
      }
      return true;
    }

    async function resmedRepositoryInstall(path, name) {
      if (!resmedOtaInstallAvailable()) {
        AirCANnect.ui.message("resmedRepositoryMsg",
          i18n.message("ota.can_required"), false, true);
        return;
      }

      const target = selectedResmedOtaTarget();
      const transport = selectedResmedOtaTransport();
      if (!confirmResmedOtaTarget(target, name)) return;

      try {
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.message("ota.installing_name", {name}), true, true);
        const request = await postResmedOta("/api/resmed-ota/install", {
          path,
          filename: name,
          transient: false,
          target,
          transport,
        });
        await waitResmedOtaStart(request.eventSerial);
        await waitResmedOta((data) => data.phase === "complete", 4200,
          request.eventSerial);
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.message("ota.complete"), true, true);
      } catch (error) {
        AirCANnect.ui.message("resmedRepositoryMsg", i18n.error(error), false, true);
      }
    }

    async function getResmedOta() {
      const eventSerial = AirCANnect.snapshots.read("resmed_ota").serial;
      const response = await AirCANnect.http.requestOk("/api/resmed-ota");
      const data = await response.json();
      if (AirCANnect.snapshots.read("resmed_ota").serial === eventSerial) {
        AirCANnect.snapshots.publish("resmed_ota", data);
      }
      return data;
    }

    async function waitResmedOta(predicate, attempts, afterSerial) {
      const data = await waitForResmedOtaSnapshot(
        (next) => !!resmedOtaError(next) || predicate(next),
        afterSerial, (attempts || 360) * 500, i18n.message("ota.resmed_timeout"));
      const error = resmedOtaError(data);
      if (error) throw i18n.failure(error);
      return data;
    }

    async function waitResmedOtaStart(afterSerial, attempts) {
      const data = await waitForResmedOtaSnapshot(
        (next) => next.active || !!resmedOtaError(next),
        afterSerial, (attempts || 20) * 500,
        i18n.message("ota.resmed_not_started"));
      const error = resmedOtaError(data);
      if (error) throw i18n.failure(error);
      return data;
    }

    async function postResmedOta(url, body) {
      const eventSerial = AirCANnect.snapshots.read("resmed_ota").serial;
      const response = await AirCANnect.http.requestOk(url, {
        method: "POST",
        headers: {"Content-Type": "application/json"},
        body: JSON.stringify(body || {}),
      });
      const data = await response.json();
      if (!response.ok) {
        throw i18n.failure(data.error || data.last_error ||
          ("HTTP " + response.status));
      }
      if (!data.queued && data.result !== "queued") {
        AirCANnect.snapshots.publish("resmed_ota", data);
      }
      return {data, eventSerial};
    }

    function resmedDirectUploadProgress(name, committed, total) {
      const safeTotal = Math.max(0, Number(total) || 0);
      const safeCommitted = Math.min(safeTotal,
        Math.max(0, Number(committed) || 0));
      const percent = safeTotal > 0 ?
        Math.round((safeCommitted * 100) / safeTotal) : 0;
      const progress = document.getElementById("resmedOtaUploadProgress");
      const bar = document.getElementById("resmedOtaUploadBar");
      const cancel = document.getElementById("resmedOtaCancelBtn");
      const install = document.getElementById("resmedOtaInstallBtn");

      AirCANnect.ui.text("resmedOtaState", i18n.message("ota.uploading_name", {name}));
      AirCANnect.ui.text("resmedOtaProgress", i18n.join([percent, "% ", i18n.bytes(safeCommitted),
        " / ", i18n.bytes(safeTotal)]));
      if (progress) progress.style.display = "block";
      if (bar) bar.style.width = percent + "%";
      if (cancel) {
        cancel.style.display = "";
        cancel.disabled = false;
      }
      if (install) install.disabled = true;
    }

    async function resmedOtaInstall() {
      const file = document.getElementById("resmedOtaFile").files[0];
      if (!file) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.select_image"), false, true);
        return;
      }

      const target = selectedResmedOtaTarget();
      const transport = selectedResmedOtaTransport();
      if (!resmedOtaInstallAvailable()) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.can_required"), false, true);
        return;
      }
      if (!confirmResmedOtaTarget(target, file.name)) return;

      try {
        const current = await getResmedOta();
        if (current.active) {
          throw i18n.failure("ota.resmed_busy");
        }

        const operation = AirCANnect.uploads.begin();
        if (!operation) throw i18n.failure("storage.upload_busy");

        resmedUploadOperation = operation;
        resmedDirectUploadBusy = true;
        const install = document.getElementById("resmedOtaInstallBtn");
        if (install) install.disabled = true;
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.uploading"), true, true);
        const uploaded = await operation.file(file, "/aircannect", {
            fileIndex: 0,
            fileCount: 1,
            progress: resmedDirectUploadProgress,
            filename: "resmed-ota-input.image",
            conflict: "replace",
            confirmReplace: false,
          });
        if (!uploaded) throw i18n.failure("ota.upload_incomplete");

        operation.close();
        if (resmedUploadOperation === operation) resmedUploadOperation = null;
        resmedDirectUploadBusy = false;
        const request = await postResmedOta("/api/resmed-ota/install", {
          path: "/aircannect/resmed-ota-input.image",
          filename: file.name,
          transient: true,
          target,
          transport,
        });
        await waitResmedOtaStart(request.eventSerial);
        await waitResmedOta((data) => data.phase === "complete", 4200,
          request.eventSerial);
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.complete"), true, true);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.error(error), false, true);
        loadResmedOta(false);
      } finally {
        if (resmedUploadOperation) {
          resmedUploadOperation.close();
          resmedUploadOperation = null;
        }
        resmedDirectUploadBusy = false;
      }
    }

    function resmedOtaCompleteText(data) {
      if (data.operation === "dump") return resmedOtaDumpSavedText(data);
      return i18n.message(data.operation === "read_ota_key" ?
        "ota.key_ready" : "ota.complete");
    }

    async function finishResmedServiceRead(result) {
      AirCANnect.ui.message("resmedOtaMsg", resmedOtaCompleteText(result), true, true);
      if (result.operation !== "read_ota_key") {
        loadResmedRepository(true);
        return;
      }

      // The secret is fetched once, outside the shared status/snapshot path.
      const response = await AirCANnect.http.request("/api/resmed-ota/ota-key", {
        method: "POST",
        cache: "no-store",
        headers: {"Content-Type": "application/json"},
        body: JSON.stringify({action: "result", result_id: result.ota_key_result_id}),
      });
      const data = await response.json();
      if (!response.ok) throw i18n.failure(data.error || "ota_key_result_unavailable");

      document.getElementById("resmedOtaKeyValue").value = data.key;
      const dialog = document.getElementById("resmedOtaKeyDialog");
      AirCANnect.ui.clearMessage("resmedOtaKeyMsg");
      AirCANnect.ui.text("resmedOtaKeyQuestion", i18n.message(data.matches ?
        "ota.key_already_saved" : data.configured ? "ota.key_replace_question" :
        "ota.key_save_question"));
      document.getElementById("resmedOtaKeySaveBtn").hidden = data.matches;
      i18n.text(document.getElementById("resmedOtaKeyCloseBtn"),
        i18n.message(data.matches ? "ui.close" : "ota.key_close"));
      dialog.showModal();
    }

    async function resmedOtaReadKey() {
      if (resmedKeyBusy || resmedKeySaving) return;
      if (!confirm(i18n.t("ota.key_read_confirm"))) return;

      resmedKeyBusy = true;
      document.getElementById("resmedOtaKeyReadBtn").disabled = true;
      try {
        const request = await postResmedOta("/api/resmed-ota/ota-key", {action: "read"});
        const result = await waitResmedOta((data) =>
          data.operation === "read_ota_key" &&
          (data.phase === "complete" || data.confirmation_required), 4200,
          request.eventSerial);
        if (!result.confirmation_required) await finishResmedServiceRead(result);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.error(error), false, true);
      } finally {
        resmedKeyBusy = false;
        document.getElementById("resmedOtaKeyReadBtn").disabled =
          !resmedCanAvailable || !!resmedOtaData?.active ||
          resmedDirectUploadBusy || resmedKeySaving;
      }
    }

    function closeResmedOtaKey() {
      if (resmedKeySaving) return;
      document.getElementById("resmedOtaKeyValue").value = "";
      document.getElementById("resmedOtaKeyDialog").close();
    }

    async function copyResmedOtaKey() {
      const field = document.getElementById("resmedOtaKeyValue");
      if (!field.value) return;
      try {
        if (navigator.clipboard && window.isSecureContext) {
          await navigator.clipboard.writeText(field.value);
        } else {
          // The device WebUI is also used over plain HTTP on the LAN.
          field.focus();
          field.select();
          if (!document.execCommand("copy")) throw i18n.failure("ota.key_copy_failed");
        }
        AirCANnect.ui.message("resmedOtaKeyMsg", i18n.message("ota.key_copied"), true);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaKeyMsg", i18n.message("ota.key_copy_failed"), false);
      }
    }

    async function saveResmedOtaKey() {
      const field = document.getElementById("resmedOtaKeyValue");
      if (!field.value || resmedKeySaving) return;
      const save = document.getElementById("resmedOtaKeySaveBtn");
      const close = document.getElementById("resmedOtaKeyCloseBtn");
      resmedKeySaving = true;
      save.disabled = true;
      close.disabled = true;
      AirCANnect.ui.clearMessage("resmedOtaKeyMsg");

      try {
        const afterSerial = AirCANnect.snapshots.read("config").serial;
        const response = await AirCANnect.http.requestOk("/api/config", {
          method: "POST",
          headers: {"Content-Type": "application/json"},
          body: JSON.stringify({as11_ota_key: field.value}),
        });
        const update = await response.json();
        if (!Number(update.revision)) throw i18n.failure("error.missing_config_revision");

        const result = await AirCANnect.snapshots.wait("config",
          (data) => Number(data.revision) === Number(update.revision), afterSerial,
          5000, i18n.message("error.config_timeout"));
        if (!result.ok) throw i18n.failure(result.error || "error.config_failed");

        field.value = "";
        document.getElementById("resmedOtaKeyDialog").close();
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.key_saved"), true, true);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaKeyMsg", i18n.error(error), false);
      } finally {
        resmedKeySaving = false;
        save.disabled = false;
        close.disabled = false;
      }
    }

    async function resmedOtaDump() {
      try {
        const request = await postResmedOta("/api/resmed-ota/dump", {});
        await waitResmedOtaStart(request.eventSerial);
        const result = await waitResmedOta((data) =>
          data.phase === "complete" || data.confirmation_required, 4200,
          request.eventSerial);
        if (result.confirmation_required) return;

        await finishResmedServiceRead(result);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.error(error), false, true);
      }
    }

    async function resmedOtaConfirmBootloader() {
      const current = await getResmedOta();
      if (!current.confirmation_required || !current.recovery_available) return;
      const prompt = current.operation === "read_ota_key" ?
        "ota.key_recovery_confirm" : "ota.recovery_confirm";
      if (!confirm(i18n.t(prompt, {path: current.recovery_path}))) {
        return;
      }

      try {
        const request = await postResmedOta(
          "/api/resmed-ota/dump/confirm", {
          confirm: "INSTALL_PATCHED_BOOTLOADER",
        });
        const result = await waitResmedOta(
          (data) => data.phase === "complete", 4200,
          request.eventSerial);
        await finishResmedServiceRead(result);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.error(error), false, true);
      }
    }

    async function resmedOtaCancel() {
      if (!confirm(i18n.t("ota.cancel_confirm"))) {
        return;
      }

      try {
        if (resmedUploadOperation) await resmedUploadOperation.cancel();
        await postResmedOta("/api/resmed-ota/abort", {});
        AirCANnect.ui.message("resmedOtaMsg", i18n.message("ota.cancelled"), false, true);
      } catch (error) {
        AirCANnect.ui.message("resmedOtaMsg", i18n.error(error), false, true);
      }
    }


    AirCANnect.actions.register("ota.check", () => otaCheckForUpdates());
    AirCANnect.actions.register("ota.install-update", () =>
      otaInstallAvailableUpdate());
    AirCANnect.actions.register("ota.release-notes", () =>
      otaShowReleaseNotes());
    AirCANnect.actions.register("ota.source", (_event, element) =>
      otaSourceChanged(element.dataset.value));
    AirCANnect.actions.register("ota.install", () => otaInstall());
    AirCANnect.actions.register("resmed.transport", () => {
      resmedTransportChosen = true;
      loadResmedOta(false);
    });
    AirCANnect.actions.register("resmed.repository-choose", () =>
      resmedRepositoryChooseFiles());
    AirCANnect.actions.register("resmed.dump", () => resmedOtaDump());
    AirCANnect.actions.register("resmed.key-read", () => resmedOtaReadKey());
    AirCANnect.actions.register("resmed.key-copy", () => copyResmedOtaKey());
    AirCANnect.actions.register("resmed.key-save", () => saveResmedOtaKey());
    AirCANnect.actions.register("resmed.key-close", () => closeResmedOtaKey());
    AirCANnect.startup.register(() => {
      const dialog = document.getElementById("resmedOtaKeyDialog");
      dialog.addEventListener("cancel", (event) => {
        if (resmedKeySaving) event.preventDefault();
      });
      dialog.addEventListener("close", () => {
        document.getElementById("resmedOtaKeyValue").value = "";
        AirCANnect.ui.clearMessage("resmedOtaKeyMsg");
      });
    });
    AirCANnect.actions.register("resmed.repository-refresh", () =>
      loadResmedRepository(true));
    AirCANnect.actions.register("resmed.dump-confirm", () =>
      resmedOtaConfirmBootloader());
    AirCANnect.actions.register(
      "resmed.repository-files", (_event, element) =>
        resmedRepositoryFilesSelected(element));
    AirCANnect.actions.register("resmed.repository-cancel", () =>
      resmedRepositoryCancelUpload());
    AirCANnect.actions.register("resmed.install", () => resmedOtaInstall());
    AirCANnect.actions.register("resmed.cancel", () => resmedOtaCancel());
    AirCANnect.pages.onLoad("ota", () => loadOta());
    AirCANnect.snapshots.subscribe("ota", applyOtaSnapshot, false);
    AirCANnect.events.subscribe("ota", (_data, event) => { lastOtaEventId = event.lastEventId; });
    AirCANnect.snapshots.subscribe(
      "resmed_ota", applyResmedOtaSnapshot, false);
    AirCANnect.events.subscribe("resmed_ota", () => {});
    AirCANnect.events.subscribe("resmed_repository", (data) => {
      renderResmedRepositoryStatus(data);
      if (resmedRepositoryLoaded && data.state === "ready" &&
          Number(data.revision) !== resmedRepositoryCatalogRevision) {
        loadResmedRepository(false);
      }
    });
})();
