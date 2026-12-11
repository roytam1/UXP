/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

"use strict";

var Cc = Components.classes;
var Ci = Components.interfaces;
var Cr = Components.results;
var Cu = Components.utils;

Cu.import("resource://gre/modules/OAuth2.jsm");
Cu.import("resource://gre/modules/OAuth2CustomDetails.jsm");
Cu.import("resource://gre/modules/OAuth2Providers.jsm");
Cu.import("resource://gre/modules/Services.jsm");
Cu.import("resource://gre/modules/XPCOMUtils.jsm");
Cu.import("resource://services-common/utils.js");
Cu.import("resource:///modules/gloda/log4moz.js");

Cu.importGlobalProperties(["btoa"]);

const log = Log4Moz.getConfiguredLogger("oauth2");

/**
 * A collection of `OAuth2` objects that have previously been created.
 */
const oAuth2Objects = new Set();

/**
 * The last queued access token request for each login origin.
 */
const tokenRequestQueues = new Map();

/**
 * The in-progress access token request for each login origin and username.
 */
const pendingRequests = new Map();

function scopeSet(aScopeString) {
  if (!aScopeString) {
    return new Set();
  }
  return new Set(aScopeString.split(" ").filter(Boolean));
}

function isSuperset(aSuperset, aSubset) {
  for (let item of aSubset) {
    if (!aSuperset.has(item)) {
      return false;
    }
  }
  return true;
}

function OAuth2Module() {}

OAuth2Module.prototype = {
  // XPCOM registration stuff
  QueryInterface: XPCOMUtils.generateQI([Ci.msgIOAuth2Module]),
  classID: Components.ID("{b63d8e4c-bf60-439b-be0e-7c9f67291042}"),

  initFromSmtp(aServer) {
    let customDetails = OAuth2CustomDetails.fromOutgoingServer(aServer);
    return this.initFromHostname(
      aServer.hostname,
      aServer.username,
      "smtp",
      customDetails
    );
  },

  initFromMail(aServer) {
    let customDetails = OAuth2CustomDetails.fromIncomingServer(aServer);
    return this.initFromHostname(
      aServer.realHostName,
      aServer.username,
      aServer.type,
      customDetails
    );
  },

  initFromHostname(aHostname, aUsername, aType, aCustomDetails) {
    if (typeof aCustomDetails == "undefined") {
      aCustomDetails = null;
    }

    let doOverrides = Boolean(aCustomDetails && aCustomDetails.useCustomDetails);

    let details = doOverrides
      ? this._getDetailsWithOverrides(
          aHostname,
          aUsername,
          aType,
          aCustomDetails
        )
      : OAuth2Providers.getHostnameDetails(aHostname, aType, aUsername);

    if (!details) {
      return false;
    }

    let { issuer, allScopes, requiredScopes } = details;

    let issuerDetails = doOverrides
      ? this._getIssuerWithOverrides(issuer, aCustomDetails)
      : OAuth2Providers.getIssuerDetails(issuer);

    if (!issuerDetails || !issuerDetails.clientId) {
      return false;
    }

    this._username = aUsername;
    this._loginOrigin = "oauth://" + issuer;
    this._scope = allScopes;
    this._requiredScopes = scopeSet(requiredScopes);

    for (let oauth of oAuth2Objects) {
      if (
        oauth.loginOrigin == this._loginOrigin &&
        oauth.authorizationEndpoint == issuerDetails.authorizationEndpoint &&
        oauth.username == aUsername &&
        isSuperset(scopeSet(oauth.scope), this._requiredScopes)
      ) {
        log.debug(
          `Found existing OAuth2 object for ${this._username} at ${issuer}`
        );
        this._oauth = oauth;
        break;
      }
    }

    if (!this._oauth) {
      log.debug(
        `Creating a new OAuth2 object for ${this._username} at ${issuer} with scope=${this._scope}`
      );
      let refreshToken = this.getRefreshToken();

      this._oauth = new OAuth2(this._scope, issuerDetails);
      this._oauth.loginOrigin = this._loginOrigin;
      this._oauth.username = aUsername;
      oAuth2Objects.add(this._oauth);

      this._oauth.extraAuthParams = [["login_hint", aUsername]];

      this._oauth.requestWindowTitle = Services.strings
        .createBundle("chrome://messenger/locale/messenger.properties")
        .formatStringFromName("oauth2WindowTitle", [aUsername, aHostname], 2);

      this._oauth.refreshToken = refreshToken;
    }

    return true;
  },

  getRefreshToken() {
    let logins = Services.logins.findLogins({}, this._loginOrigin, null, "");
    for (let login of logins) {
      if (login.username != this._username) {
        continue;
      }

      if (isSuperset(scopeSet(login.httpRealm), this._requiredScopes)) {
        this._scope = login.httpRealm;
        return login.password;
      }
    }
    return "";
  },

  setRefreshToken(aToken) {
    this._oauth.refreshToken = aToken;

    let scope = this._oauth.scope || this._scope;
    let grantedScopes = scopeSet(scope);

    let logins = Services.logins.findLogins({}, this._loginOrigin, null, "");
    let didChangePassword = false;
    for (let login of logins) {
      if (login.username != this._username) {
        continue;
      }

      let loginScopes = scopeSet(login.httpRealm);
      if (isSuperset(grantedScopes, loginScopes) && aToken) {
        let propBag = Cc["@mozilla.org/hash-property-bag;1"].createInstance(
          Ci.nsIWritablePropertyBag
        );
        let updated = false;
        if (login.password != aToken) {
          propBag.setProperty("password", aToken);
          updated = true;
        }
        if (grantedScopes.size > loginScopes.size) {
          propBag.setProperty("httpRealm", scope);
          updated = true;
        }
        if (updated) {
          propBag.setProperty("timePasswordChanged", Date.now());
          Services.logins.modifyLogin(login, propBag);
        }
        didChangePassword = true;
      }
    }

    if (!didChangePassword && aToken) {
      let login = Cc["@mozilla.org/login-manager/loginInfo;1"].createInstance(
        Ci.nsILoginInfo
      );
      login.init(this._loginOrigin, null, scope, this._username, aToken, "", "");
      Services.logins.addLogin(login);
    }
  },

  clearAccessToken() {
    if (this._oauth) {
      this._oauth.accessToken = null;
    }
  },

  clearTokens() {
    if (!this._oauth) {
      return;
    }
    this._oauth.refreshToken = null;
    this._oauth.accessToken = null;

    let scope = this._oauth.scope || this._scope;
    let grantedScopes = scopeSet(scope);

    let logins = Services.logins.findLogins({}, this._loginOrigin, null, "");
    for (let login of logins) {
      if (login.username != this._username) {
        continue;
      }
      if (isSuperset(grantedScopes, scopeSet(login.httpRealm))) {
        Services.logins.removeLogin(login);
      }
    }
  },

  cancelPrompt() {
    if (!this._oauth || !this._oauth.request) {
      return;
    }
    this._oauth.onAuthorizationFailed(null, {}, true);
    this._oauth.finishAuthorizationRequest();
  },

  _getDetailsWithOverrides(aHostname, aUsername, aType, aCustomDetails) {
    if (aCustomDetails instanceof OAuth2CustomDetails) {
      return {
        issuer: aCustomDetails.issuer,
        allScopes: aCustomDetails.scopes,
        requiredScopes: aCustomDetails.scopes,
      };
    }

    let details = OAuth2Providers.getHostnameDetails(aHostname, aType, aUsername);
    if (!aCustomDetails) {
      return details;
    }

    if (!details) {
      if (!aCustomDetails.issuer || !aCustomDetails.scopes) {
        return null;
      }
      details = {
        issuer: aCustomDetails.issuer,
        allScopes: aCustomDetails.scopes,
        requiredScopes: aCustomDetails.scopes,
      };
    } else {
      details.issuer = aCustomDetails.issuer || details.issuer;
      details.allScopes = aCustomDetails.scopes || details.allScopes;
      details.requiredScopes = aCustomDetails.scopes || details.requiredScopes;
    }

    return details;
  },

  _getIssuerWithOverrides(aIssuer, aCustomDetails) {
    let issuerDetails = OAuth2Providers.getIssuerDetails(aIssuer);
    if (aCustomDetails) {
      issuerDetails = Object.assign({}, issuerDetails || {});
      let attributes = [
        "clientId",
        "authorizationEndpoint",
        "tokenEndpoint",
        "redirectionEndpoint",
        "clientSecret",
        "issuerIdentifier",
      ];
      for (let key of attributes) {
        if (aCustomDetails.hasOwnProperty(key) && aCustomDetails[key]) {
          issuerDetails[key] = aCustomDetails[key];
        }
      }
      for (let key of ["usePKCE", "useExternalBrowser"]) {
        issuerDetails[key] = aCustomDetails[key];
      }
    }
    if (!issuerDetails) {
      return null;
    }
    return issuerDetails;
  },

  connect(aWithUI, aListener) {
    this._fetchAccessToken(aListener, aWithUI);
  },

  _fetchAccessToken(aListener, aShouldPrompt) {
    let origin = this._loginOrigin;
    let getToken = () =>
      this._getAccessToken(aShouldPrompt).catch(aEx => {
        log.error(`Getting an access token for ${origin} failed: ${aEx}`);
        return null;
      });
    let notify = aToken => {
      if (aToken === null) {
        aListener.onFailure(Cr.NS_ERROR_ABORT);
      } else {
        aListener.onSuccess(aToken);
      }
    };

    if (
      this._oauth &&
      this._oauth.accessToken &&
      !this._oauth.tokenExpired &&
      this._oauth.scope == this._scope
    ) {
      getToken().then(notify);
      return;
    }

    let key = `${origin}/${this._username}`;
    let pending = pendingRequests.get(key);
    if (pending) {
      pending.then(aToken => {
        if (aToken === null) {
          notify(null);
        } else {
          this._fetchAccessToken(aListener, aShouldPrompt);
        }
      });
      return;
    }

    let previous = tokenRequestQueues.get(origin) || Promise.resolve();
    let request = previous.then(getToken).then(
      aToken => {
        pendingRequests.delete(key);
        return aToken;
      },
      aErr => {
        pendingRequests.delete(key);
        return null;
      }
    );
    pendingRequests.set(key, request);
    tokenRequestQueues.set(origin, request);
    request.then(aToken => {
      if (tokenRequestQueues.get(origin) === request) {
        tokenRequestQueues.delete(origin);
      }
      notify(aToken);
    });
  },

  _getAccessToken(aShouldPrompt) {
    let oldRefreshToken = this._oauth.refreshToken;
    return this._oauth.connect(aShouldPrompt, false).then(
      () => {
        if (
          this._oauth.refreshToken != oldRefreshToken ||
          this._oauth.scope != this._scope
        ) {
          this.setRefreshToken(this._oauth.refreshToken);
          this._scope = this._oauth.scope;
        }
        return this._oauth.accessToken;
      },
      () => null
    );
  },

  buildXOAuth2String() {
    return btoa(
      CommonUtils.encodeUTF8(
        `user=${this._username}\x01auth=Bearer ${this._oauth.accessToken}\x01\x01`
      )
    );
  },
};

OAuth2Module._forgetObjects = function() {
  log.debug("Clearing all OAuth2 objects from cache");
  for (let oauth of oAuth2Objects) {
    oauth.refreshToken = null;
    oauth.accessToken = null;
  }
  oAuth2Objects.clear();
  OAuth2.clearState();
};

OAuth2Module._forgetObjectsMatching = function(aOrigin, aUsername) {
  log.debug(`Clearing OAuth2 objects for ${aUsername} at ${aOrigin} from cache`);
  for (let oauth of oAuth2Objects) {
    if (oauth.loginOrigin == aOrigin && oauth.username == aUsername) {
      oauth.refreshToken = null;
      oauth.accessToken = null;
      oAuth2Objects.delete(oauth);
    }
  }
};

const observer = {
  observe(aSubject, aTopic, aData) {
    if (aTopic == "passwordmgr-storage-changed") {
      if (aData == "removeLogin") {
        aSubject.QueryInterface(Ci.nsILoginInfo);
        if (aSubject.origin.startsWith("oauth://")) {
          OAuth2Module._forgetObjectsMatching(
            aSubject.origin,
            aSubject.username
          );
        }
      } else if (aData == "removeAllLogins") {
        OAuth2Module._forgetObjects();
      }
    } else if (aTopic == "quit-application-granted") {
      Services.obs.removeObserver(this, "passwordmgr-storage-changed");
      Services.obs.removeObserver(this, "quit-application-granted");
    }
  },
};
Services.obs.addObserver(observer, "passwordmgr-storage-changed", false);
Services.obs.addObserver(observer, "quit-application-granted", false);

var NSGetFactory = XPCOMUtils.generateNSGetFactory([OAuth2Module]);
