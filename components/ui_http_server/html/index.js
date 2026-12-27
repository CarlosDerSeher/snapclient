'use strict';

/**
 * Shared JavaScript utilities for ESP32 Snapclient UI
 */

// Get backend URL from query parameter (e.g., ?backend=http://192.168.1.100)
// This allows testing the UI locally while communicating with the actual device.
// Only there: on a page that comes from a board, a link with ?backend= could put
// foreign content next to the login.
function getBackendURL() {
  if (window.location.protocol !== 'file:' &&
      !['localhost', '127.0.0.1'].includes(window.location.hostname)) {
    return '';
  }
  const urlParams = new URLSearchParams(window.location.search);
  const backend = urlParams.get('backend');
  if (backend) {
    console.log('Using backend:', backend);
    return backend;
  }
  // Default: use relative URLs (same server)
  return '';
}

const BACKEND_URL = getBackendURL();

/**
 * Make a GET request to the device
 * @param {string} endpoint - API endpoint path
 * @returns {Promise<Response>} Fetch response
 */
async function getRequest(endpoint) {
  // The board drops its oldest connection when the browser opens more than it keeps; a GET on
  // the dropped connection fails with a network error (TypeError), so try it again.
  for (let attempt = 1; ; attempt++) {
    try {
      const response = await fetch(BACKEND_URL + endpoint);
      if (!response.ok) {
        throw new Error(`HTTP error! status: ${response.status}`);
      }
      return response;
    } catch (error) {
      if (error instanceof TypeError && attempt < 3) {
        await new Promise(resolve => setTimeout(resolve, 200 * attempt));
        continue;
      }
      console.error(`Error fetching ${endpoint}:`, error);
      throw error;
    }
  }
}

/**
 * Make a POST request to the device
 * @param {string} endpoint - API endpoint path
 * @param {object} data - Optional data to send
 * @returns {Promise<Response>} Fetch response
 */
async function postRequest(endpoint, data = null) {
  try {
    // signed (and the body encrypted) with the device password, auth.js
    const response = await authFetch(endpoint, { method: 'POST', body: data || undefined });
    if (!response.ok) {
      throw new Error(`HTTP error! status: ${response.status}`);
    }
    return response;
  } catch (error) {
    console.error(`Error posting to ${endpoint}:`, error);
    throw error;
  }
}

/**
 * Get a parameter value from the device
 * @param {string} paramKey - Parameter key
 * @returns {Promise<number|string|null>} Parameter value or null on error
 */
async function getParameter(paramKey) {
  try {
    const response = await getRequest(`/get?param=${paramKey}`);
    const value = await response.text();
    // Return as string for hostname and snapserver_host
    if (paramKey === 'hostname' || paramKey === 'snapserver_host') {
      return value.trim();
    }
    // For snapserver_port, handle empty string
    if (paramKey === 'snapserver_port') {
      const trimmed = value.trim();
      return trimmed === '' ? '' : parseFloat(trimmed);
    }
    return parseFloat(value);
  } catch (error) {
    console.error(`Error fetching parameter ${paramKey}:`, error);
    return null;
  }
}

/**
 * Update a parameter on the device
 * @param {string} paramKey - Parameter key
 * @param {number|string} value - Parameter value
 * @returns {Promise<boolean>} True if successful
 */
async function setParameter(paramKey, value) {
  try {
    await postRequest(`/post?param=${paramKey}&value=${encodeURIComponent(value)}`);
    return true;
  } catch (error) {
    console.error(`Error setting parameter ${paramKey}:`, error);
    return false;
  }
}

/**
 * Delete a parameter from NVS (clear to default)
 * @param {string} paramKey - Parameter key
 * @returns {Promise<boolean>} True if successful
 */
async function deleteParameter(paramKey) {
  try {
    const response = await authFetch(`/delete?param=${paramKey}`, { method: 'DELETE' });
    if (!response.ok) {
      throw new Error(`HTTP error ${response.status}`);
    }
    return true;
  } catch (error) {
    console.error(`Error deleting parameter ${paramKey}:`, error);
    return false;
  }
}

/**
 * Show an error message to the user
 * @param {string} message - Error message to display
 * @param {HTMLElement} container - Container element to show error in
 */
function showError(message, container) {
  container.innerHTML = `<div class="error">${message}</div>`;
}

/**
 * Show a loading message to the user
 * @param {string} message - Loading message to display
 * @param {HTMLElement} container - Container element to show message in
 */
function showLoading(message, container) {
  container.innerHTML = `<div class="loading">${message}</div>`;
}
/**
 * Level meter like on a mixing desk: the first `lit` segments light up, each
 * in its own color ('g' green, 'y' yellow, 'r' red), with `text` underneath.
 * `text` must already be HTML-safe.
 */
function levelMeter(lit, colors, text) {
  const segs = colors.map((c, i) => `<span class="${i < lit ? c : ''}"></span>`).join('');
  return `<div class="meter">${segs}</div><div class="meter-text">${text}</div>`;
}

/**
 * Wi-Fi signal as a level meter: one segment per 5 dB from -95 dBm, full at
 * -45 dBm; red where the link gets unreliable, green from -75 dBm on.
 */
function signalMeter(rssi) {
  if (rssi === null || rssi === undefined || rssi === 0) {
    return levelMeter(0, Array(10).fill(''), 'no signal');
  }
  const lit = Math.max(1, Math.min(10, Math.round((rssi + 95) / 5)));
  const word = rssi >= -55 ? 'excellent' : rssi >= -67 ? 'good' : rssi >= -75 ? 'fair' : 'weak';
  return levelMeter(lit, ['r', 'r', 'y', 'y', 'g', 'g', 'g', 'g', 'g', 'g'],
                    `${word} (${Math.round(rssi)} dBm)`);
}
