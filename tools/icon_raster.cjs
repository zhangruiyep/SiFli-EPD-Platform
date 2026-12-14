/* Shared rasterization for platform and application icons. */
const sharp = require('sharp');

function inkBounds(data, width, height, threshold) {
    let left = width, top = height, right = -1, bottom = -1;
    for (let y = 0; y < height; ++y) for (let x = 0; x < width; ++x) {
        if (data[(y * width + x) * 4 + 3] < threshold) continue;
        left = Math.min(left, x); top = Math.min(top, y);
        right = Math.max(right, x); bottom = Math.max(bottom, y);
    }
    return right < left ? null : {left, top, width: right - left + 1, height: bottom - top + 1};
}

async function renderIcon(source, size, visibleHeight, options = {}) {
    const rgb = options.color === 'white' ? 255 : 0;
    const {data, info} = await sharp(source, {density: 384})
        .resize(size, size, {fit: 'contain', background: {r: 0, g: 0, b: 0, alpha: 0}})
        .toColourspace('srgb').ensureAlpha().raw().toBuffer({resolveWithObject: true});
    if (info.channels !== 4 || info.width !== size || info.height !== size)
        throw new Error(`Unexpected icon format: ${source}`);
    if (options.slash) {
        const mkLine = w => Buffer.from(
            `<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none">`
            + `<line x1="3.4" y1="3.4" x2="20.6" y2="20.6" stroke="#000" stroke-width="${w}" stroke-linecap="round"/></svg>`
        );
        const gap = (await sharp(mkLine(4.6), {density: 384}).resize(size, size).ensureAlpha().raw().toBuffer());
        const sl = (await sharp(mkLine(2.1), {density: 384}).resize(size, size).ensureAlpha().raw().toBuffer());
        for (let i = 0; i < data.length; i += 4) {
            const ab = Math.floor(data[i + 3] * (255 - gap[i + 3]) / 255);
            const a = Math.min(255, ab + sl[i + 3] - Math.floor(ab * sl[i + 3] / 255));
            data[i] = data[i + 1] = data[i + 2] = rgb;
            data[i + 3] = Math.round(a / 17) * 17;
        }
    } else {
        for (let i = 0; i < data.length; i += 4) {
            data[i] = data[i + 1] = data[i + 2] = rgb;
            data[i + 3] = Math.round(data[i + 3] / 17) * 17;
        }
    }
    if (visibleHeight) {
        const bounds = inkBounds(data, size, size, 1);
        if (!bounds) throw new Error(`Empty status icon: ${source}`);
        /* Calibrate after resampling, against the half-coverage stroke edge. */
        for (let height = visibleHeight; height <= visibleHeight + 8; ++height) {
            const sample = await sharp(data, {raw: {width: size, height: size, channels: 4}})
                .extract(bounds).resize({height}).raw().toBuffer({resolveWithObject: true});
            for (let i = 3; i < sample.data.length; i += 4)
                sample.data[i] = Math.round(sample.data[i] / 17) * 17;
            const ink = inkBounds(sample.data, sample.info.width, sample.info.height, 128);
            if (ink && ink.height === visibleHeight)
                return sharp(sample.data, {raw: sample.info}).extract(ink).png().toBuffer();
        }
        throw new Error(`Cannot calibrate ${source} to ${visibleHeight}px`);
    }
    if (options.optical) {
        const bounds = inkBounds(data, size, size, 1);
        if (bounds) {
            const gmean = Math.sqrt(bounds.width * bounds.height);
            const metric = 0.5 * gmean + 0.5 * Math.max(bounds.width, bounds.height);
            let scale = options.optical / metric;
            let nw = Math.max(1, Math.min(size - 2, Math.round(bounds.width * scale)));
            let nh = Math.max(1, Math.min(size - 2, Math.round(bounds.height * scale)));
            if (nw === size - 2 || nh === size - 2) {
                const s2 = Math.min((size - 2) / bounds.width, (size - 2) / bounds.height);
                nw = Math.max(1, Math.round(bounds.width * s2));
                nh = Math.max(1, Math.round(bounds.height * s2));
            }
            const resized = await sharp(data, {raw: {width: size, height: size, channels: 4}})
                .extract(bounds).resize(nw, nh).raw().toBuffer({resolveWithObject: true});
            const canvas = Buffer.alloc(size * size * 4);
            const ox = Math.floor((size - nw) / 2), oy = Math.floor((size - nh) / 2);
            for (let y = 0; y < nh; ++y) for (let x = 0; x < nw; ++x) {
                const s = (y * nw + x) * 4, d = ((oy + y) * size + (ox + x)) * 4;
                canvas[d] = canvas[d + 1] = canvas[d + 2] = rgb;
                canvas[d + 3] = Math.round(resized.data[s + 3] / 17) * 17;
            }
            return sharp(canvas, {raw: {width: size, height: size, channels: 4}}).png().toBuffer();
        }
    }
    return sharp(data, {raw: {width: size, height: size, channels: 4}}).png().toBuffer();
}

module.exports = {renderIcon};
