/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Built-in OAuth2 provider scopes, hostnames, and issuer definitions.
 */
var EXPORTED_SYMBOLS = ["kHostnames", "kIssuers"];

var { utils: Cu } = Components;

Cu.import("resource://gre/modules/Services.jsm");

const GOOGLE_SCOPES = {
  imap: "https://mail.google.com/",
  pop3: "https://mail.google.com/",
  smtp: "https://mail.google.com/",
  carddav: "https://www.googleapis.com/auth/carddav",
  caldav: "https://www.googleapis.com/auth/calendar",
};
const FASTMAIL_SCOPES = {
  imap: "https://www.fastmail.com/dev/protocol-imap",
  pop3: "https://www.fastmail.com/dev/protocol-pop",
  smtp: "https://www.fastmail.com/dev/protocol-smtp",
  carddav: "https://www.fastmail.com/dev/protocol-carddav",
  caldav: "https://www.fastmail.com/dev/protocol-caldav",
};
const COMCAST_SCOPES = "https://email.comcast.net/ profile openid";
const MICROSOFT_SCOPES = {
  imap: "https://outlook.office.com/IMAP.AccessAsUser.All",
  pop3: "https://outlook.office.com/POP.AccessAsUser.All",
  smtp: "https://outlook.office.com/SMTP.Send",
  extra: "offline_access",
};
const SEZNAM_SCOPES = "identity calendar email";

/**
 * Map of hostnames to [issuer, scope].
 */
var kHostnames = new Map([
  // imap.googlemail.com, pop.googlemail.com, smtp.googlemail.com
  ["googlemail.com", ["accounts.google.com", GOOGLE_SCOPES]],
  // imap.gmail.com, pop.gmail.com, smtp.gmail.com, smtp-relay.gmail.com
  ["gmail.com", ["accounts.google.com", GOOGLE_SCOPES]],
  ["www.googleapis.com", ["accounts.google.com", GOOGLE_SCOPES.carddav]],
  [
    "apidata.googleusercontent.com",
    ["accounts.google.com", GOOGLE_SCOPES.caldav],
  ],

  ["imap.mail.ru", ["o2.mail.ru", "mail.imap"]],
  ["smtp.mail.ru", ["o2.mail.ru", "mail.imap"]],

  ["imap.yandex.com", ["oauth.yandex.com", "mail:imap_full"]],
  ["smtp.yandex.com", ["oauth.yandex.com", "mail:smtp"]],

  ["imap.seznam.cz", ["Seznam.cz", SEZNAM_SCOPES]],
  ["smtp.seznam.cz", ["Seznam.cz", SEZNAM_SCOPES]],
  ["pop3.seznam.cz", ["Seznam.cz", SEZNAM_SCOPES]],
  ["caldav.seznam.cz", ["Seznam.cz", SEZNAM_SCOPES]],
  ["carddav.seznam.cz", ["Seznam.cz", SEZNAM_SCOPES]],
  ["carddav-personal.seznam.cz", ["Seznam.cz", SEZNAM_SCOPES]],

  ["yahoo.com", ["login.yahoo.com", "mail-w ycal-w sdct-w"]],
  ["att.net", ["login.yahoo.com", "mail-w ycal-w sdct-w"]],

  ["aol.com", ["login.aol.com", "mail-w ycal-w sdct-w"]],

  // outlook.office365.com, smtp.office365.com
  ["office365.com", ["login.microsoftonline.com", MICROSOFT_SCOPES]],
  // autodiscover-s.outlook.com, smtp-mail.outlook.com
  ["outlook.com", ["login.microsoftonline.com", MICROSOFT_SCOPES]],
  // autodiscover.hotmail.com
  ["hotmail.com", ["login.microsoftonline.com", MICROSOFT_SCOPES]],

  ["imap.fastmail.com", ["www.fastmail.com", FASTMAIL_SCOPES]],
  ["pop.fastmail.com", ["www.fastmail.com", FASTMAIL_SCOPES]],
  ["smtp.fastmail.com", ["www.fastmail.com", FASTMAIL_SCOPES]],
  ["carddav.fastmail.com", ["www.fastmail.com", FASTMAIL_SCOPES.carddav]],
  ["caldav.fastmail.com", ["www.fastmail.com", FASTMAIL_SCOPES.caldav]],

  ["imap.comcast.net", ["comcast.net", COMCAST_SCOPES]],
  ["pop.comcast.net", ["comcast.net", COMCAST_SCOPES]],
  ["smtp.comcast.net", ["comcast.net", COMCAST_SCOPES]],
]);

/**
 * @typedef IssuerDetails
 * The information required to perform OAuth authentication with a provider.
 * See RFC 6749 for more information.
 *
 * @property {string} name - Internal name identifying the details object.
 * @property {boolean} builtIn - Whether the details are built-in to `kIssuers`.
 * @property {string} clientId - Identifies the OAuth client to the server.
 * @property {string} [clientSecret] - Secret to verify clientId, if required.
 * @property {string} [issuerIdentifier] - Issuer identifier, as defined by
 *   RFC 9207, if one is expected.
 * @property {string} authorizationEndpoint - OAuth authorization endpoint URL.
 * @property {string} tokenEndpoint - OAuth token endpoint URL.
 * @property {string} [redirectionEndpoint] - OAuth redirection endpoint.
 * @property {boolean} [usePKCE] - The issuer uses PKCE (RFC 7636).
 * @property {boolean} [useExternalBrowser] - Whether to use the external
 *   browser OAuth login flow.
 */
var kIssuers = new Map([
  [
    "accounts.google.com",
    {
      name: "accounts.google.com",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.google.clientid", "406964657835-aq8lmia8j95dhl1a2bvharmfk3t1hgqj.apps.googleusercontent.com"),
      clientSecret: Services.prefs.getCharPref("oauth2.google.clientsecret", "kSmqreRr0qwBWJgbf5Y-PjSU"),
      issuerIdentifier: "https://accounts.google.com",
      authorizationEndpoint: "https://accounts.google.com/o/oauth2/auth",
      tokenEndpoint: "https://www.googleapis.com/oauth2/v3/token",
      usePKCE: true,
      useExternalBrowser: true,
    },
  ],
  [
    "o2.mail.ru",
    {
      name: "o2.mail.ru",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.mailru.clientid", "thunderbird"),
      clientSecret: Services.prefs.getCharPref("oauth2.mailru.clientsecret", "I0dCAXrcaNFujaaY"),
      authorizationEndpoint: "https://o2.mail.ru/login",
      tokenEndpoint: "https://o2.mail.ru/token",
      redirectionEndpoint: "http://localhost",
    },
  ],
  [
    "oauth.yandex.com",
    {
      name: "oauth.yandex.com",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.yandex.clientid", ""),
      clientSecret: Services.prefs.getCharPref("oauth2.yandex.clientsecret", ""),
      authorizationEndpoint: "https://oauth.yandex.com/authorize",
      tokenEndpoint: "https://oauth.yandex.com/token",
      useExternalBrowser: true,
      redirectionEndpoint: "http://localhost",
    },
  ],
  [
    "Seznam.cz",
    {
      name: "Seznam.cz",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.seznam.clientid", ""),
      authorizationEndpoint: "https://login.seznam.cz/api/v1/oauth/auth",
      tokenEndpoint: "https://login.seznam.cz/api/v1/oauth/token",
      redirectionEndpoint: "http://127.0.0.1/seznam",
      issuerIdentifier: "https://login.seznam.cz",
      usePKCE: true,
      useExternalBrowser: true,
    },
  ],
  [
    "login.yahoo.com",
    {
      name: "login.yahoo.com",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.yahoo.clientid", ""),
      authorizationEndpoint: "https://api.login.yahoo.com/oauth2/request_auth",
      tokenEndpoint: "https://api.login.yahoo.com/oauth2/get_token",
      redirectionEndpoint: "https://127.0.0.1",
      usePKCE: true,
    },
  ],
  [
    "login.aol.com",
    {
      name: "login.aol.com",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.aol.clientid", ""),
      authorizationEndpoint: "https://api.login.aol.com/oauth2/request_auth",
      tokenEndpoint: "https://api.login.aol.com/oauth2/get_token",
      redirectionEndpoint: "https://127.0.0.1",
      usePKCE: true,
    },
  ],
  [
    "login.microsoftonline.com",
    {
      name: "login.microsoftonline.com",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.microsoft.clientid", ""),
      authorizationEndpoint:
        "https://login.microsoftonline.com/common/oauth2/v2.0/authorize",
      tokenEndpoint:
        "https://login.microsoftonline.com/common/oauth2/v2.0/token",
      useExternalBrowser: true,
    },
  ],
  [
    "www.fastmail.com",
    {
      name: "www.fastmail.com",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.fastmail.clientid", ""),
      issuerIdentifier: "https://api.fastmail.com",
      authorizationEndpoint: "https://api.fastmail.com/oauth/authorize",
      tokenEndpoint: "https://api.fastmail.com/oauth/refresh",
      usePKCE: true,
      useExternalBrowser: true,
      redirectionEndpoint: "http://127.0.0.1/fastmail",
    },
  ],
  [
    "comcast.net",
    {
      name: "comcast.net",
      builtIn: true,
      clientId: Services.prefs.getCharPref("oauth2.comcast.clientid", ""),
      clientSecret: Services.prefs.getCharPref("oauth2.comcast.clientsecret", ""),
      authorizationEndpoint: "https://oauth.xfinity.com/oauth/authorize",
      tokenEndpoint: "https://oauth.xfinity.com/oauth/token",
      usePKCE: true,
      redirectionEndpoint: "http://localhost",
    },
  ],
]);

for (const issuerDetails of kIssuers.values()) {
  Object.freeze(issuerDetails);
}
