/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

/**
 * Lookup and registration for supported OAuth2 Providers.
 */
var EXPORTED_SYMBOLS = ["OAuth2Providers"];

var {classes: Cc, interfaces: Ci, results: Cr, utils: Cu} = Components;

Cu.import("resource://gre/modules/Services.jsm");
Cu.import("resource://gre/modules/OAuth2ProviderData.jsm");

const kExtensionHostnames = new Map();
const kExtensionIssuers = new Map();

function getExtensionHostnameKey(aHostname, aEmailDomain = null) {
  if (aEmailDomain) {
    return `${aHostname}|${aEmailDomain}`;
  }
  return aHostname;
}

function getUsernameDomain(aUsername) {
  if (typeof aUsername != "string") {
    return null;
  }

  const parts = aUsername.split("@");
  if (parts.length != 2 || !parts[0] || !parts[1]) {
    return null;
  }

  return parts[1].toLowerCase();
}

/**
 * OAuth2Providers: Methods to lookup OAuth2 parameters for supported OAuth2
 * providers.
 */
var OAuth2Providers = {

  /**
   * Map a hostname to the relevant issuer and scope.
   *
   * @param {string} aHostname - The hostname of the server.
   * @param {string} aType - The type of activity we need a token for,
   *   e.g. "imap", "pop3", "smtp", "caldav", "carddav".
   * @param {string} [aUsername] - Optional authentication username.
   * @returns {object|undefined} { issuer, allScopes, requiredScopes }
   */
  getHostnameDetails(aHostname, aType, aUsername) {
    if (!aType) {
      throw new Error("passing a `aType` argument is required");
    }

    const details =
      this._getExtensionDetails(aHostname, aUsername) ||
      this._getBuiltInDetails(aHostname);

    if (!details) {
      return undefined;
    }

    let [issuer, scopes] = details;

    if (typeof scopes == "string") {
      return { issuer, allScopes: scopes, requiredScopes: scopes };
    }

    const allScopes = combineScopes(Object.keys(scopes).map(k => scopes[k]));
    if (!scopes[aType]) {
      return undefined;
    }

    const requiredScopes = combineScopes([scopes[aType], scopes.extra]);
    return { issuer, allScopes, requiredScopes };
  },

  _getExtensionDetails(aHostname, aUsername) {
    let hostname = aHostname.toLowerCase();
    const emailDomain = getUsernameDomain(aUsername);

    while (hostname.includes(".")) {
      if (emailDomain) {
        const domainSpecificDetails = kExtensionHostnames.get(
          getExtensionHostnameKey(hostname, emailDomain)
        );
        if (domainSpecificDetails) {
          return domainSpecificDetails;
        }
      }

      const unrestrictedDetails = kExtensionHostnames.get(
        getExtensionHostnameKey(hostname)
      );
      if (unrestrictedDetails) {
        return unrestrictedDetails;
      }

      hostname = hostname.replace(/^[^.]*[.]/, "");
    }

    return undefined;
  },

  _getBuiltInDetails(aHostname) {
    // During CardDAV SRV autodiscovery (RFC 6764 section 6, RFC 2782),
    // providers such as Fastmail may return SRV targets with encoded
    // subdomains (e.g. d[0-9]+.carddav.fastmail.com). Look up the hostname
    // and strip subdomains until a match is found.
    let hostname = aHostname.toLowerCase();
    while (hostname.includes(".")) {
      const foundHost = kHostnames.get(hostname);
      if (foundHost) {
        return foundHost;
      }
      hostname = hostname.replace(/^[^.]*[.]/, "");
    }
    return undefined;
  },

  /**
   * Map an issuer to OAuth2 account details.
   *
   * @param {string} aIssuer - The organization issuing OAuth2 parameters.
   * @returns {object|undefined}
   */
  getIssuerDetails(aIssuer) {
    let details = kExtensionIssuers.get(aIssuer);
    if (details) {
      return details;
    }
    return kIssuers.get(aIssuer);
  },

  /**
   * Add a provider at run-time.
   */
  registerProvider(aDetails, aHostnames, aScopes, aEmailDomains = []) {
    const issuer = aDetails.name;

    if (kIssuers.has(issuer) || kExtensionIssuers.has(issuer)) {
      throw new Error(`Issuer ${issuer} already registered.`);
    }

    const normalizedHostnames = aHostnames.map(aHostname =>
      aHostname.trim().toLowerCase()
    );
    const normalizedEmailDomains = aEmailDomains.map(aEmailDomain =>
      aEmailDomain.trim().toLowerCase()
    );

    for (const hostname of normalizedHostnames) {
      try {
        Services.eTLD.getBaseDomainFromHost(hostname);
      } catch (error) {
        if (error.result == Cr.NS_ERROR_INSUFFICIENT_DOMAIN_LEVELS) {
          throw new Error(
            `OAuth provider hostname ${hostname} must not be a public suffix.`
          );
        }
        throw error;
      }
    }

    if (new Set(normalizedHostnames).size != normalizedHostnames.length) {
      throw new Error("Duplicate hostname in OAuth provider registration.");
    }

    if (new Set(normalizedEmailDomains).size != normalizedEmailDomains.length) {
      throw new Error("Duplicate email domain in OAuth provider registration.");
    }

    const registrationKeys = new Set();

    if (normalizedEmailDomains.length) {
      for (const hostname of normalizedHostnames) {
        for (const emailDomain of normalizedEmailDomains) {
          registrationKeys.add(getExtensionHostnameKey(hostname, emailDomain));
        }
      }
    } else {
      for (const hostname of normalizedHostnames) {
        registrationKeys.add(getExtensionHostnameKey(hostname));
      }
    }

    const conflicting = [];
    for (const key of registrationKeys) {
      if (kExtensionHostnames.has(key)) {
        conflicting.push(key);
      }
    }
    if (conflicting.length > 0) {
      throw new Error(
        `OAuth provider registration(s) ${conflicting.join(", ")} are already registered by an extension provider.`
      );
    }

    const issuerDetails = Object.assign({}, aDetails, { builtIn: false });
    Object.freeze(issuerDetails);

    kExtensionIssuers.set(issuer, issuerDetails);

    const extensionDetails = [issuer, aScopes];
    for (const key of registrationKeys) {
      kExtensionHostnames.set(key, extensionDetails);
    }
  },

  /**
   * Remove a runtime-added provider. Built-in providers cannot be removed.
   */
  unregisterProvider(aIssuer) {
    if (!kExtensionIssuers.has(aIssuer)) {
      if (kIssuers.has(aIssuer)) {
        throw new Error(`Refusing to unregister built-in provider ${aIssuer}.`);
      }
      throw new Error(`Issuer ${aIssuer} was not registered.`);
    }

    kExtensionIssuers.delete(aIssuer);

    for (const [key, entry] of kExtensionHostnames) {
      if (entry[0] == aIssuer) {
        kExtensionHostnames.delete(key);
      }
    }
  },
};

function combineScopes(aScopeStrings) {
  const scopes = new Set();
  for (const scopeString of aScopeStrings) {
    if (!scopeString) {
      continue;
    }
    for (const scope of scopeString.split(" ")) {
      if (scope) {
        scopes.add(scope);
      }
    }
  }
  return Array.from(scopes).join(" ");
}
