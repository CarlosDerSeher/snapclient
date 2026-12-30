/**
 * HMAC: RFC2104 message authentication code.
 * @module
 */
import { abytes, aexists, ahash, aoutput, _checkOutputLength, clean, _digestOutput, _hashOnce, } from './utils.js';
/**
 * Internal class for HMAC.
 * Accepts any byte key, although RFC 2104 §3 recommends keys at least
 * `HashLen` bytes long.
 */
export class _HMAC {
    oHash;
    iHash;
    blockLen;
    outputLen;
    canXOF = false;
    finished = false;
    destroyed = false;
    constructor(hash, key) {
        ahash(hash);
        abytes(key, undefined, 'key');
        this.iHash = hash.create();
        if (typeof this.iHash.update !== 'function')
            throw new Error('expected Hash instance');
        this.blockLen = this.iHash.blockLen;
        this.outputLen = this.iHash.outputLen;
        const blockLen = this.blockLen;
        const pad = new Uint8Array(blockLen);
        let hashedKey;
        let oHash;
        try {
            if (key.length > blockLen) {
                const keyHash = hash.create();
                try {
                    // Use owned storage so cleanup can wipe the intermediate with custom hash adapters.
                    hashedKey = new Uint8Array(_checkOutputLength(keyHash.outputLen));
                    keyHash.update(key).digestInto(hashedKey);
                }
                finally {
                    keyHash.destroy();
                }
            }
            pad.set(hashedKey ?? key);
            for (let i = 0; i < pad.length; i++)
                pad[i] ^= 0x36;
            this.iHash.update(pad);
            // Absorb the first block now so clones inherit the keyed outer hash.
            this.oHash = oHash = hash.create();
            for (let i = 0; i < pad.length; i++)
                pad[i] ^= 0x36 ^ 0x5c;
            oHash.update(pad);
        }
        catch (error) {
            this.iHash.destroy();
            oHash?.destroy();
            throw error;
        }
        finally {
            clean(pad);
            if (hashedKey)
                clean(hashedKey);
        }
    }
    update(buf) {
        aexists(this);
        this.iHash.update(buf);
        return this;
    }
    digestInto(out) {
        aexists(this);
        aoutput(out, this);
        this.finished = true;
        const buf = out.subarray(0, this.outputLen);
        // Reuse the first outputLen bytes for the inner digest; the outer hash consumes them before
        // overwriting that same prefix with the final tag, leaving any oversized tail untouched.
        this.iHash.digestInto(buf);
        this.oHash.update(buf);
        this.oHash.digestInto(buf);
        this.destroy();
    }
    digest() {
        aexists(this);
        return _digestOutput(this);
    }
    _cloneInto(to) {
        // Create new instance without calling constructor since the key
        // is already in state and we don't know it.
        const existing = to;
        to ||= Object.create(Object.getPrototypeOf(this), {});
        const { oHash, iHash, finished, destroyed, blockLen, outputLen, canXOF } = this;
        to = to;
        to.finished = finished;
        to.destroyed = destroyed;
        to.blockLen = blockLen;
        to.outputLen = outputLen;
        to.canXOF = canXOF;
        // Only an existing destination has inner hash states to reuse; a fresh clone must not read
        // `oHash` / `iHash` (a polluted Object.prototype value would reach the inner _cloneInto()).
        to.oHash = oHash._cloneInto(existing?.oHash);
        to.iHash = iHash._cloneInto(existing?.iHash);
        return to;
    }
    clone() {
        return this._cloneInto();
    }
    destroy() {
        this.destroyed = true;
        this.oHash.destroy();
        this.iHash.destroy();
    }
}
export const hmac = /* @__PURE__ */ (() => {
    const hmac_ = ((hash, key, message) => _hashOnce(new _HMAC(hash, key), message));
    hmac_.create = (hash, key) => new _HMAC(hash, key);
    return hmac_;
})();
