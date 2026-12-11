/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Authorization request transports (internal browser window and external
 * browser loopback server) for OAuth2.
 */
var EXPORTED_SYMBOLS = [
  "InternalRequest",
  "ExternalRequest",
  "OAuth2RequestState",
];

var { classes: Cc, interfaces: Ci, results: Cr, utils: Cu } = Components;

Cu.import("resource://gre/modules/Services.jsm");
Cu.import("resource://gre/modules/XPCOMUtils.jsm");
Cu.import("resource://services-common/utils.js");
Cu.import("resource:///modules/gloda/log4moz.js");

Cu.importGlobalProperties(["URL"]);

XPCOMUtils.defineLazyModuleGetter(
  this,
  "OAuth2PageGenerator",
  "resource://gre/modules/OAuth2PageGenerator.jsm"
);

const log = Log4Moz.getConfiguredLogger("oauth2");

/**
 * Map to a lock allowing only one connecting internal window per endpoint.
 */
var gConnecting = new Map();

// Rate limit external browser requests with a per-endpoint cooldown.
const COOLDOWN_MS = 3 * 1000;
var gCooldown = new Map();

var OAuth2RequestState = {
  isConnecting(aEndpoint) {
    return Boolean(gConnecting.get(aEndpoint));
  },

  setConnecting(aEndpoint, aValue) {
    gConnecting.set(aEndpoint, aValue);
  },

  isOnCooldown(aEndpoint) {
    return (gCooldown.get(aEndpoint) || 0) > Date.now();
  },

  clearState() {
    log.debug("Clearing state");
    gCooldown.clear();
    gConnecting.clear();
  },
};

function openExternalURL(aURLStr) {
  let uri = Services.io.newURI(aURLStr, null, null);
  let extProtSvc = Cc[
    "@mozilla.org/uriloader/external-protocol-service;1"
  ].getService(Ci.nsIExternalProtocolService);
  extProtSvc.loadURI(uri, null);
}

function InternalRequest(aOAuth) {
  this.oauth = aOAuth;
  this.url = "";
  this.redirectURI = aOAuth.redirectionEndpoint;
  this.iconURI = "";
  this._active = true;
  this._listener = null;
}

InternalRequest.prototype = {
  start(aAuthEndpointURL) {
    this.url = aAuthEndpointURL.href;
    gConnecting.set(this.oauth.authorizationEndpoint, true);

    const windowPrivacy = Services.prefs.getBoolPref(
      "oauth2.usePrivateBrowser",
      false
    )
      ? "private"
      : "non-private";
    const windowFeatures = `${this.oauth.requestWindowFeatures},${windowPrivacy}`;

    Services.ww.openWindow(
      null,
      this.oauth.requestWindowURI,
      null,
      windowFeatures,
      { wrappedJSObject: this }
    );
    return true;
  },

  close() {
    this._active = false;
    if (this._listener) {
      this._listener._cleanUp();
    }
  },

  cancelled() {
    if (!this._active) {
      return;
    }

    this.oauth.finishAuthorizationRequest();
    this.oauth.onAuthorizationFailed(
      Cr.NS_ERROR_ABORT,
      '{ "error": "cancelled" }',
      true
    );
  },

  loaded(aWindow, aWebProgress) {
    if (!this._active) {
      return;
    }

    this._listener = {
      window: aWindow,
      webProgress: aWebProgress,
      _oauth: this.oauth,
      redirectURI: this.redirectURI,

      QueryInterface: XPCOMUtils.generateQI([
        Ci.nsIWebProgressListener,
        Ci.nsISupportsWeakReference,
      ]),

      _cleanUp() {
        this.webProgress.removeProgressListener(this);
        this.window.close();
        delete this.window;
      },

      _checkForRedirect(aURL) {
        if (!aURL.startsWith(this.redirectURI)) {
          return;
        }

        this._oauth.finishAuthorizationRequest();
        this._oauth.onAuthorizationReceived(aURL);
      },

      onStateChange(aWebProgress, aRequest, aStateFlags) {
        if (
          aRequest &&
          aRequest.name &&
          aStateFlags &
          (Ci.nsIWebProgressListener.STATE_START |
            Ci.nsIWebProgressListener.STATE_IS_NETWORK)
        ) {
          this._checkForRedirect(aRequest.name);
        }
      },
      onLocationChange(aWebProgress, aRequest, aLocation) {
        this._checkForRedirect(aLocation.spec);
      },
      onProgressChange() {},
      onStatusChange() {},
      onSecurityChange() {},
    };
    aWebProgress.addProgressListener(
      this._listener,
      Ci.nsIWebProgress.NOTIFY_ALL
    );
    aWindow.document.title = this.oauth.requestWindowTitle;
  },
};

function ExternalRequest(aOAuth) {
  this.oauth = aOAuth;
  this.redirectURI = aOAuth.redirectionEndpoint;
  this._loopbackRedirectListener = null;
  this._active = true;
  this._sourceWindow = null;
  this._authEndpointURL = null;
  this.authHost = "";
  this.promptWindow = null;
}

ExternalRequest.prototype = {
  start(aAuthEndpointURL) {
    const recentWindow = Services.wm.getMostRecentWindow(null);
    if (recentWindow) {
      this._sourceWindow = Cu.getWeakReference(recentWindow);
    }
    this._authEndpointURL = aAuthEndpointURL;
    this.authHost = aAuthEndpointURL.hostname;
    gConnecting.set(this.oauth.authorizationEndpoint, true);

    Services.ww.openWindow(
      null,
      "chrome://messenger/content/oauth2Prompt.xul",
      null,
      "chrome,dialog,centerscreen,resizable=no",
      { wrappedJSObject: this }
    );

    return true;
  },

  launchBrowser() {
    if (!this._active || !this._authEndpointURL) {
      return false;
    }
    try {
      openExternalURL(this._authEndpointURL.href);
    } catch (e) {
      log.error("Failed to launch external browser: " + e);
      return false;
    }

    const endpoint = this.oauth.authorizationEndpoint;
    gCooldown.set(endpoint, Date.now() + COOLDOWN_MS);

    return true;
  },

  cancelled() {
    if (!this._active) {
      return;
    }
    this._active = false;
    this.promptWindow = null;
    this.oauth.finishAuthorizationRequest();
    this.oauth.onAuthorizationFailed(
      Cr.NS_ERROR_ABORT,
      '{ "error": "cancelled" }',
      true
    );
  },

  close() {
    this._active = false;
    this.closeLoopbackRedirectListener();
    if (this.promptWindow && !this.promptWindow.closed) {
      this.promptWindow.close();
    }
    this.promptWindow = null;
    this._sourceWindow = null;
  },

  closeLoopbackRedirectListener() {
    if (this._loopbackRedirectListener) {
      this._loopbackRedirectListener.close();
      this._loopbackRedirectListener = null;
    }
  },

  startLoopbackRedirectListener() {
    this.closeLoopbackRedirectListener();
    let baseURI;
    try {
      baseURI = new URL(this.oauth.redirectionEndpoint);
    } catch (e) {
      return false;
    }

    let socket;
    try {
      socket = Cc["@mozilla.org/network/server-socket;1"].createInstance(
        Ci.nsIServerSocket
      );
      socket.init(-1, true, -1);
    } catch (e) {
      return false;
    }

    baseURI.port = socket.port;
    const callbackPrefix = baseURI.toString();
    const self = this;
    const listener = {
      QueryInterface: XPCOMUtils.generateQI([Ci.nsIServerSocketListener]),
      _oauth: this.oauth,
      _closed: false,
      _receivedRequest: false,
      _connections: new Set(),
      _outputStream: null,

      close() {
        if (this._closed) {
          return;
        }
        this._closed = true;
        if (socket) {
          socket.close();
          socket = null;
        }
        for (const connection of this._connections) {
          connection.close();
        }
      },

      _claimConnection(aConnection) {
        if (this._closed || this._receivedRequest) {
          return false;
        }
        this._receivedRequest = true;
        this._closed = true;
        if (socket) {
          socket.close();
          socket = null;
        }
        for (const otherConnection of this._connections) {
          if (otherConnection != aConnection) {
            otherConnection.close();
          }
        }
        this._outputStream = aConnection.detachOutputStream();
        return true;
      },

      _respond(aStatusLine, aBody) {
        if (!this._outputStream) {
          return;
        }
        const response = CommonUtils.encodeUTF8(
          `HTTP/1.1 ${aStatusLine}\r\n` +
            "Content-Type: text/html; charset=utf-8\r\n" +
            "Content-Security-Policy: default-src 'none'; img-src data:; style-src 'unsafe-inline'\r\n" +
            "Cache-Control: no-store\r\n" +
            "Connection: close\r\n\r\n" +
            aBody
        );
        this._outputStream.write(response, response.length);
        this._outputStream.close();
        this._outputStream = null;
      },

      _completeWithURL(aURL, aConnection) {
        if (!this._claimConnection(aConnection)) {
          return;
        }

        const parsedUrl = new URL(aURL);
        if (this._oauth.checkResultURL(parsedUrl)) {
          OAuth2PageGenerator.generateSuccessPage()
            .then(aPageSource => {
              this._respond("200 OK", aPageSource);
            })
            .catch(aError => log.error(aError));
        } else {
          OAuth2PageGenerator.generateErrorPage()
            .then(aPageSource => {
              this._respond("200 OK", aPageSource);
            })
            .catch(aError => log.error(aError));
        }
        Services.tm.mainThread.dispatch(() => {
          self._returnFocus();
          this._oauth.finishAuthorizationRequest();
          this._oauth.onAuthorizationReceived(aURL);
        }, Ci.nsIThread.DISPATCH_NORMAL);
      },

      _fail(aConnection) {
        if (!this._claimConnection(aConnection)) {
          return;
        }
        OAuth2PageGenerator.generateErrorPage()
          .then(aPageSource => {
            this._respond("400 Bad Request", aPageSource);
          })
          .catch(aError => log.error(aError));
        Services.tm.mainThread.dispatch(() => {
          self._returnFocus();
          this._oauth.finishAuthorizationRequest();
          this._oauth.onAuthorizationFailed(
            Cr.NS_ERROR_FAILURE,
            '{ "error": "authorization_failed" }'
          );
        }, Ci.nsIThread.DISPATCH_NORMAL);
      },

      onSocketAccepted(aSocket, aTransport) {
        if (this._closed) {
          aTransport.close(Cr.NS_ERROR_ABORT);
          return;
        }

        const connection = {
          QueryInterface: XPCOMUtils.generateQI([Ci.nsIInputStreamCallback]),
          _listener: this,
          _transport: aTransport,
          _inputStream: aTransport
            .openInputStream(0, 0, 0)
            .QueryInterface(Ci.nsIAsyncInputStream),
          _outputStream: aTransport.openOutputStream(0, 0, 0),
          _buffer: "",

          close() {
            if (!this._transport) {
              return;
            }
            this._inputStream.close();
            this._outputStream.close();
            this._transport.close(Cr.NS_OK);
            this._transport = null;
            this._listener._connections.delete(this);
          },

          detachOutputStream() {
            this._inputStream.close();
            const outputStream = this._outputStream;
            this._outputStream = null;
            this._transport = null;
            this._listener._connections.delete(this);
            return outputStream;
          },

          onInputStreamReady(aStream) {
            const MAX_REQUEST_LINE_BYTES = 8192;

            if (this._listener._closed) {
              this.close();
              return;
            }

            let available;
            try {
              available = aStream.available();
            } catch (e) {
              this.close();
              return;
            }

            if (available <= 0) {
              aStream.asyncWait(this, 0, 0, Services.tm.mainThread);
              return;
            }

            const scriptableStream = Cc[
              "@mozilla.org/scriptableinputstream;1"
            ].createInstance(Ci.nsIScriptableInputStream);
            scriptableStream.init(aStream);
            this._buffer += scriptableStream.read(available);

            const requestLineEnd = this._buffer.indexOf("\r\n");
            if (requestLineEnd < 0) {
              if (this._buffer.length > MAX_REQUEST_LINE_BYTES) {
                this._listener._fail(this);
                return;
              }
              aStream.asyncWait(this, 0, 0, Services.tm.mainThread);
              return;
            }

            const requestLine = this._buffer.substring(0, requestLineEnd);
            const match = /^GET\s+(\S+)(?:\s|$)/.exec(requestLine);
            if (!match) {
              this._listener._fail(this);
              return;
            }

            try {
              const url = new URL(match[1], callbackPrefix).toString();
              this._listener._completeWithURL(url, this);
            } catch (e) {
              this._listener._fail(this);
            }
          },
        };
        this._connections.add(connection);
        connection._inputStream.asyncWait(
          connection,
          0,
          0,
          Services.tm.mainThread
        );
      },

      onStopListening() {},
    };

    socket.asyncListen(listener);
    this._loopbackRedirectListener = listener;

    this.redirectURI = this.oauth.redirectionEndpoint.endsWith("/")
      ? callbackPrefix
      : callbackPrefix.replace(/\/$/, "");

    return true;
  },

  _returnFocus() {
    if (Services.focus.activeWindow) {
      return;
    }
    let win = null;
    if (this._sourceWindow) {
      win = this._sourceWindow.get();
    }
    if (!win) {
      win = Services.wm.getMostRecentWindow(null);
    }
    this._sourceWindow = null;
    if (!win) {
      return;
    }
    if (typeof win.restore == "function") {
      win.restore();
    }
    win.focus();
  },
};
