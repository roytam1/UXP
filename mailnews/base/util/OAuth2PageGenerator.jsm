/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

var EXPORTED_SYMBOLS = ["OAuth2PageGenerator"];

var { utils: Cu } = Components;

Cu.import("resource://gre/modules/Services.jsm");
Cu.import("resource://gre/modules/XPCOMUtils.jsm");

XPCOMUtils.defineLazyGetter(this, "gBundle", function() {
  return Services.strings.createBundle(
    "chrome://messenger/locale/messenger.properties"
  );
});

function htmlEscape(aStr) {
  return String(aStr)
    .replace(/&/g, "&amp;")
    .replace(/>/g, "&gt;")
    .replace(/</g, "&lt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&apos;");
}

function getBasePage(aTitle, aSubtitle, aBody) {
  let safeTitle = htmlEscape(aTitle);
  let safeSubtitle = htmlEscape(aSubtitle);
  let safeBody = htmlEscape(aBody).replace(/\n/g, "<br>");

  return (
    "<!DOCTYPE html>\n" +
    "<html>\n" +
    "<head>\n" +
    '<meta charset="utf-8">\n' +
    `<title>${safeTitle}</title>\n` +
    '<meta name="color-scheme" content="light dark">\n' +
    "<style>\n" +
    "body { font-family: sans-serif; }\n" +
    "dt { font-weight: bold; }\n" +
    "dd { margin-bottom: 10px; }\n" +
    "@media (prefers-color-scheme: dark) { body { background: #0d1117; color: #c9d1d9; } a { color: #58a6ff; } }\n" +
    "</style>\n" +
    "</head>\n" +
    "<body>\n" +
    `<h1>${safeTitle}</h1>\n` +
    `<h2>${safeSubtitle}</h2>\n` +
    `<p>${safeBody}</p>\n` +
    "</body>\n" +
    "</html>\n"
  );
}

var OAuth2PageGenerator = {
  generateSuccessPage() {
    let title = gBundle.GetStringFromName("oauthSuccessTitle");
    let subtitle = gBundle.GetStringFromName("oauthSuccessSubtitle");
    let body = gBundle.GetStringFromName("oauthSuccessBody");
    return Promise.resolve(getBasePage(title, subtitle, body));
  },

  generateErrorPage() {
    let title = gBundle.GetStringFromName("oauthErrorTitle");
    let subtitle = gBundle.GetStringFromName("oauthErrorSubtitle");
    let body = gBundle.GetStringFromName("oauthErrorBody");
    return Promise.resolve(getBasePage(title, subtitle, body));
  },
};
