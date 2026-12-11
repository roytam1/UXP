/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Provides OAuth 2.0 authentication.
 * @see RFC 6749
 */
var EXPORTED_SYMBOLS = ["OAuth2"];

var {classes: Cc, interfaces: Ci, results: Cr, utils: Cu} = Components;

Cu.import("resource://gre/modules/Services.jsm");
Cu.import("resource://gre/modules/OAuth2Request.jsm");
Cu.import("resource://services-common/utils.js");
Cu.import("resource:///modules/gloda/log4moz.js");

Cu.importGlobalProperties(["URL", "URLSearchParams"]);

const log = Log4Moz.getConfiguredLogger("oauth2");

function generateRandomURLToken(aByteLength) {
  let rng = Cc["@mozilla.org/security/random-generator;1"].getService(
    Ci.nsIRandomGenerator
  );
  let bytes = rng.generateRandomBytes(aByteLength);
  let bin = "";
  for (let i = 0; i < bytes.length; i++) {
    bin += String.fromCharCode(bytes[i]);
  }
  return CommonUtils.encodeBase64URL(bin, false);
}

function sha256Base64URL(aStr) {
  let converter = Cc[
    "@mozilla.org/intl/scriptableunicodeconverter"
  ].createInstance(Ci.nsIScriptableUnicodeConverter);
  converter.charset = "UTF-8";
  let data = converter.convertToByteArray(aStr, {});
  let hasher = Cc["@mozilla.org/security/hash;1"].createInstance(
    Ci.nsICryptoHash
  );
  hasher.init(hasher.SHA256);
  hasher.update(data, data.length);
  return CommonUtils.encodeBase64URL(hasher.finish(false), false);
}

/**
 * POST form-encoded data without sending an Origin header.
 *
 * @param {string} aURL
 * @param {URLSearchParams} aData
 * @returns {Promise<object>}
 */
function oauth2Post(aURL, aData) {
  // XXX: fetch() sends an Origin header on POST requests, which Microsoft
  // rejects with AADSTS90023 (native application type required).
  return new Promise((aResolve, aReject) => {
    let xhr = Cc["@mozilla.org/xmlextras/xmlhttprequest;1"].createInstance(
      Ci.nsIXMLHttpRequest
    );
    xhr.open("POST", aURL, true);
    xhr.setRequestHeader(
      "Content-Type",
      "application/x-www-form-urlencoded"
    );
    xhr.onload = () => {
      try {
        aResolve(JSON.parse(xhr.responseText));
      } catch (e) {
        aReject(e);
      }
    };
    xhr.onerror = () => {
      aReject(new Error("Token request failed with status " + xhr.status));
    };
    xhr.send(aData.toString());
  });
}

/**
 * Constructor for the OAuth2 object.
 *
 * @param {?string} aScope - The scope as specified by RFC 6749 Section 3.3.
 *   Will not be included in the requests if falsy.
 * @param {object} aIssuerDetails
 * @param {string} aIssuerDetails.authorizationEndpoint - The authorization
 *   endpoint as defined by RFC 6749 Section 3.1.
 * @param {?string} aIssuerDetails.issuerIdentifier - The expected issuer
 *   identifier, as defined by RFC 9207.
 * @param {string} aIssuerDetails.clientId - The client_id as specified by RFC
 *   6749 Section 2.3.1.
 * @param {string} aIssuerDetails.clientSecret - The client_secret as specified
 *   in RFC 6749 Section 2.3.1. Will not be included in the requests if null.
 * @param {boolean} aIssuerDetails.usePKCE - Whether to use PKCE as specified
 *   in RFC 7636 during the OAuth registration process.
 * @param {boolean} aIssuerDetails.useExternalBrowser - Whether to use the
 *   external browser OAuth login flow.
 * @param {string} aIssuerDetails.redirectionEndpoint - The redirect_uri as
 *   specified by RFC 6749 Section 3.1.2.
 * @param {string} aIssuerDetails.tokenEndpoint - The token endpoint as defined
 *   by RFC 6749 Section 3.2.
 */
function OAuth2(aScope, aIssuerDetails) {
  this.scope = aScope;
  this.authorizationEndpoint = aIssuerDetails.authorizationEndpoint;
  this.issuerIdentifier = aIssuerDetails.issuerIdentifier || null;
  this.clientId = aIssuerDetails.clientId;
  this.consumerSecret = aIssuerDetails.clientSecret || null;
  this.usePKCE = Boolean(aIssuerDetails.usePKCE);
  this.useExternalBrowser = Boolean(aIssuerDetails.useExternalBrowser);
  this.redirectionEndpoint =
    aIssuerDetails.redirectionEndpoint || "http://127.0.0.1";
  this.tokenEndpoint = aIssuerDetails.tokenEndpoint;

  this.extraAuthParams = [];
  this.log = log;
}

OAuth2.prototype = {
  clientId: null,
  consumerSecret: null,
  requestWindowURI: "chrome://messenger/content/browserRequest.xul",
  requestWindowFeatures: "chrome,centerscreen,width=980,height=750",
  requestWindowTitle: "",
  scope: null,
  usePKCE: false,
  codeVerifier: null,

  accessToken: null,
  refreshToken: null,
  tokenExpires: 0,
  request: null,

  _isRetrying: false,
  _authorizationState: null,
  _requestRedirectURI: null,
  _authorizationReceived: false,

  /**
   * Obtain an access token for this endpoint.
   *
   * @param {boolean} aWithUI
   * @param {boolean} aRefresh
   * @returns {Promise}
   */
  connect(aWithUI, aRefresh) {
    if (this.accessToken && !this.tokenExpired && !aRefresh) {
      return this._promise || Promise.resolve();
    }

    let resolveFn;
    let rejectFn;
    this._promise = new Promise((aResolve, aReject) => {
      resolveFn = aResolve;
      rejectFn = aReject;
    });
    this._resolve = resolveFn;
    this._reject = rejectFn;

    if (this.refreshToken) {
      this.requestAccessToken(this.refreshToken, true);
    } else if (!aWithUI) {
      log.warn("Attempted OAuth flow with no UI");
      this._reject('{ "error": "auth_noui" }');
    } else if (OAuth2RequestState.isConnecting(this.authorizationEndpoint)) {
      log.warn("Attempted OAuth flow with a window already active");
      this._reject("Window already open");
    } else if (OAuth2RequestState.isOnCooldown(this.authorizationEndpoint)) {
      log.warn("Attempted OAuth flow with a cooldown still active");
      this._reject("Cooldown still active");
    } else {
      this.requestAuthorization();
    }

    return this._promise;
  },

  /**
   * True if the token has expired, or will expire within the grace time.
   */
  get tokenExpired() {
    const OAUTH_GRACE_TIME_MS = 30 * 1000;
    return this.tokenExpires - OAUTH_GRACE_TIME_MS < Date.now();
  },

  /**
   * Do the OAuth2 authorization flow.
   */
  requestAuthorization() {
    this._authorizationReceived = false;
    const authEndpointURL = new URL(this.authorizationEndpoint);

    authEndpointURL.searchParams.append("response_type", "code");
    authEndpointURL.searchParams.append("client_id", this.clientId);

    if (this.scope) {
      authEndpointURL.searchParams.append("scope", this.scope);
    }

    this._authorizationState = generateRandomURLToken(32);
    authEndpointURL.searchParams.append("state", this._authorizationState);

    // See RFC 7636
    if (this.usePKCE) {
      authEndpointURL.searchParams.append("code_challenge_method", "S256");

      // RFC 7636 section 4.1:
      // code_verifier = high-entropy cryptographic random STRING ... with a
      // minimum length of 43 characters and a maximum length of 128 characters.
      const codeVerifier = generateRandomURLToken(64);
      this.codeVerifier = codeVerifier;

      // RFC 7636 section 4.2:
      // code_challenge = BASE64URL-ENCODE(SHA256(ASCII(code_verifier)))
      const codeChallenge = sha256Base64URL(codeVerifier);
      authEndpointURL.searchParams.append("code_challenge", codeChallenge);
    }

    for (const [name, value] of this.extraAuthParams) {
      if (value) {
        authEndpointURL.searchParams.append(name, value);
      }
    }

    log.info(
      "Interacting with the resource owner to obtain an authorization grant " +
        "from the authorization endpoint: " +
        authEndpointURL.toString()
    );

    Services.obs.addObserver(this, "quit-application-granted", false);
    if (
      Services.prefs.getBoolPref("oauth2.useExternalBrowser", true) &&
      this.useExternalBrowser
    ) {
      this.request = new ExternalRequest(this);
      if (!this.request.startLoopbackRedirectListener()) {
        this.finishAuthorizationRequest();
        this.onAuthorizationFailed(
          Cr.NS_ERROR_FAILURE,
          '{ "error": "invalid_redirect" }'
        );
        return;
      }
    } else {
      this.request = new InternalRequest(this);
    }

    this._requestRedirectURI = this.request.redirectURI;
    authEndpointURL.searchParams.append(
      "redirect_uri",
      this.request.redirectURI
    );

    if (!this.request.start(authEndpointURL)) {
      this.finishAuthorizationRequest();
      this.onAuthorizationFailed(
        Cr.NS_ERROR_FAILURE,
        '{ "error": "external_browser_launch_failed" }'
      );
    }
  },

  finishAuthorizationRequest() {
    OAuth2RequestState.setConnecting(this.authorizationEndpoint, false);
    try {
      Services.obs.removeObserver(this, "quit-application-granted");
    } catch (e) {
      // Observer may already be removed.
    }
    if (this.request) {
      this.request.close();
      this.request = null;
    }
  },

  /**
   * Check if the redirect URL result should be handled as successful
   * authorization.
   *
   * @param {URL} aURL
   * @returns {boolean}
   */
  checkResultURL(aURL) {
    if (
      this._authorizationState &&
      this._authorizationState !== aURL.searchParams.get("state")
    ) {
      return false;
    }
    const iss = aURL.searchParams.get("iss");
    if (this.issuerIdentifier) {
      if (iss !== this.issuerIdentifier) {
        log.warn(
          `Unexpected issuer: requested ${this.issuerIdentifier}, found ${iss}.`
        );
        return false;
      }
    } else if (iss) {
      // An issuer field was present when not required. This means either:
      //   1. An OAuth provider that doesn't advertise RFC 9207 support is
      //      behaving maliciously and trying to trick us into sending it
      //      credentials for another provider who does, or
      //   2. The provider has implemented support for RFC 9207 since
      //      OAuth2Providers.jsm was last updated for them.
      // Do a best-effort check that the issuer and authorization endpoint are
      // using the same origin.
      if (new URL(iss).origin != new URL(this.authorizationEndpoint).origin) {
        log.warn(`Unexpected issuer: expected no issuer, found ${iss}.`);
        return false;
      }
    }
    return aURL.searchParams.has("code");
  },

  onAuthorizationReceived(aURL) {
    log.info("OAuth2 authorization response received: url=" + aURL);
    const url = new URL(aURL);
    const expectedState = this._authorizationState;
    this._authorizationState = null;
    if (expectedState && url.searchParams.get("state") !== expectedState) {
      this.onAuthorizationFailed(
        Cr.NS_ERROR_FAILURE,
        '{ "error": "invalid_state" }'
      );
      return;
    }
    if (this.checkResultURL(url)) {
      // @see RFC 6749 section 4.1.2: Authorization Response
      this._authorizationReceived = true;
      this.requestAccessToken(url.searchParams.get("code"), false);
    } else {
      // @see RFC 6749 section 4.1.2.1: Error Response
      if (url.searchParams.has("error")) {
        const error = url.searchParams.get("error");
        let errorDescription = url.searchParams.get("error_description") || "";
        if (error == "invalid_scope") {
          errorDescription += ` Invalid scope: ${this.scope}.`;
        }
        if (url.searchParams.has("error_uri")) {
          errorDescription += ` See ${url.searchParams.get("error_uri")}.`;
        }
        log.error(`Authorization error [${error}]: ${errorDescription}`);
      }
      this.onAuthorizationFailed(null, aURL);
    }
  },

  onAuthorizationFailed(aError, aData, aCancelled) {
    if (aCancelled && this._authorizationReceived) {
      return;
    }
    this._reject(aData);
  },

  /**
   * Request a new access token, or refresh an existing one.
   */
  requestAccessToken(aCode, aRefresh) {
    // @see RFC 6749 section 4.1.3. Access Token Request
    // @see RFC 6749 section 6. Refreshing an Access Token
    const data = new URLSearchParams();
    data.append("client_id", this.clientId);
    if (this.consumerSecret !== null) {
      // Section 2.3.1. of RFC 6749 states that empty secrets MAY be omitted
      // by the client. This OAuth implementation delegates this decision to
      // the caller: If the secret is null, it will be omitted.
      data.append("client_secret", this.consumerSecret);
    }

    if (aRefresh) {
      log.info(
        `Making a refresh request to the token endpoint: ${this.tokenEndpoint}`
      );
      data.append("grant_type", "refresh_token");
      data.append("refresh_token", aCode);
    } else {
      log.info(
        `Making access token request to the token endpoint: ${this.tokenEndpoint}`
      );
      data.append("grant_type", "authorization_code");
      data.append("code", aCode);
      data.append(
        "redirect_uri",
        this._requestRedirectURI || this.redirectionEndpoint
      );
      if (this.usePKCE) {
        data.append("code_verifier", this.codeVerifier);
      }
    }

    oauth2Post(this.tokenEndpoint, data)
      .then(aResult => {
        const resultStr = JSON.stringify(aResult);
        if ("error" in aResult) {
          // RFC 6749 section 5.2. Error Response
          let err = aResult.error;
          if ("error_description" in aResult) {
            err += "; " + aResult.error_description;
          }
          if ("error_uri" in aResult) {
            err += "; " + aResult.error_uri;
          }
          log.warn(`Error response from the authorization server: ${err}`);
          log.info(`Error response details: ${resultStr}`);

          this.accessToken = null;
          this.refreshToken = null;
          if (aResult.error == "invalid_grant" && !this._isRetrying) {
            this._isRetrying = true;
            this.requestAuthorization();
          } else {
            this._isRetrying = false;
            this._reject(err);
          }
          return;
        }

        this._isRetrying = false;

        // RFC 6749 section 5.1. Successful Response
        log.info("The authorization server issued an access token.");
        this.accessToken = aResult.access_token;
        if ("refresh_token" in aResult) {
          this.refreshToken = aResult.refresh_token;
        }
        if ("expires_in" in aResult) {
          this.tokenExpires = new Date().getTime() + aResult.expires_in * 1000;
        } else {
          this.tokenExpires = Number.MAX_VALUE;
        }
        if ("scope" in aResult && this.scope != aResult.scope) {
          const returnedScopes = aResult.scope.split(" ");
          if (
            this.tokenEndpoint.startsWith(
              "https://login.microsoftonline.com/"
            ) &&
            !returnedScopes.includes("offline_access")
          ) {
            returnedScopes.push("offline_access");
          }
          if (this.scope) {
            const deltaScope = this.scope
              .split(" ")
              .some(aScope => !returnedScopes.includes(aScope));
            if (deltaScope) {
              log.warn(
                `Scope "${this.scope}" was requested, but "${aResult.scope}" was granted.`
              );
            }
          }
          this.scope = returnedScopes.join(" ");
        }

        this._resolve();
      })
      .catch(aErr => {
        log.info(`Connection to authorization server failed: ${aErr}`);
        this._reject(aErr);
      });
  },

  observe() {
    this.finishAuthorizationRequest();
    this.onAuthorizationFailed(
      Cr.NS_ERROR_ABORT,
      '{ "error": "application_closed" }'
    );
  },
};

OAuth2.clearState = function() {
  OAuth2RequestState.clearState();
};
