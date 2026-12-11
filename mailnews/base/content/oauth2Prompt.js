/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

Components.utils.import("resource://gre/modules/Services.jsm");

var gRequest = null;

function getBundle() {
  return Services.strings.createBundle(
    "chrome://messenger/locale/messenger.properties"
  );
}

function onLoad() {
  if (window.arguments && window.arguments[0]) {
    gRequest = window.arguments[0].wrappedJSObject;
  }

  let bundle = getBundle();

  let title = bundle.GetStringFromName("oauthPromptTitle");
  if (gRequest && gRequest.oauth && gRequest.oauth.requestWindowTitle) {
    title = gRequest.oauth.requestWindowTitle;
  }
  document.title = title;

  let account = "";
  let host = "";
  if (gRequest) {
    if (gRequest.oauth && gRequest.oauth.username) {
      account = gRequest.oauth.username;
    }
    if (gRequest.authHost) {
      host = gRequest.authHost;
    }
  }

  let descEl = document.getElementById("promptDescription");
  if (account && host) {
    descEl.textContent = bundle.formatStringFromName(
      "oauthPromptDescriptionAccount",
      [account, host],
      2
    );
  } else {
    descEl.textContent = bundle.GetStringFromName("oauthPromptDescription");
  }

  let dialog = document.documentElement;
  let acceptBtn = dialog.getButton("accept");
  acceptBtn.label = bundle.GetStringFromName("oauthPromptLaunchButton");
  let copyBtn = dialog.getButton("extra1");
  copyBtn.label = bundle.GetStringFromName("oauthPromptCopyButton");

  if (gRequest) {
    gRequest.promptWindow = window;
  }
}

function onCopyURL() {
  if (!gRequest || !gRequest._authEndpointURL) {
    return;
  }

  let clipboard = Components.classes["@mozilla.org/widget/clipboardhelper;1"]
    .getService(Components.interfaces.nsIClipboardHelper);
  clipboard.copyString(gRequest._authEndpointURL.href);

  let bundle = getBundle();
  let statusRow = document.getElementById("statusRow");
  let spinner = document.getElementById("statusSpinner");
  let statusEl = document.getElementById("statusText");
  spinner.hidden = false;
  statusEl.textContent = bundle.GetStringFromName("oauthPromptCopied");
  statusRow.hidden = false;
  window.sizeToContent();
}

function onLaunchBrowser() {
  if (!gRequest) {
    return true;
  }

  let launched = gRequest.launchBrowser();
  let bundle = getBundle();
  let statusRow = document.getElementById("statusRow");
  let spinner = document.getElementById("statusSpinner");
  let statusEl = document.getElementById("statusText");
  if (launched) {
    spinner.hidden = false;
    statusEl.textContent = bundle.GetStringFromName("oauthPromptWaiting");
  } else {
    spinner.hidden = true;
    statusEl.textContent = bundle.GetStringFromName("oauthPromptLaunchFailed");
  }
  statusRow.hidden = false;
  window.sizeToContent();
  // Keep dialog open so the user can cancel or retry launching.
  return false;
}

function onCancel() {
  if (gRequest) {
    gRequest.cancelled();
  }
  return true;
}
