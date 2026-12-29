// A picture (an RGBA texture: display R'G'B', rgba16float from a deep compositor) packed for a
// 10-bit encoder (video/VideoEncoder `tenBit`): BT.709 Y'CbCr, limited range (Y' 64 to 940, Cb Cr
// 64 to 960 about 512), in two planes of 16-bit samples with the code in the top 10 bits
// (VideoToolbox's 'x420' / 'x422'): the luma rows (width samples each), then the chroma rows
// (chromaWidth Cb, Cr pairs each; `rows` 2 for 4:2:0, 1 for 4:2:2), each chroma sample the mean
// of the pixels it covers. One invocation per 32-bit word: two luma samples, or one Cb Cr pair.
// Composed after lib/gpu/computeBounds.wgsl (binding 0); the buffer is read back. The width is
// even.

struct PackSizes {
  width: u32,
  height: u32,
  chromaWidth: u32,
  chromaHeight: u32,
  rows: u32,
  reserved0: u32,
  reserved1: u32,
  reserved2: u32,
};

@group(0) @binding(1) var<uniform> sizes: PackSizes;
@group(0) @binding(2) var<storage, read_write> packed: array<u32>;
@group(0) @binding(3) var picture: texture_2d<f32>;

const lumaWeights = vec3<f32>(0.2126, 0.7152, 0.0722);

fn colorAt(x: u32, y: u32) -> vec3<f32> {
  let at = vec2<i32>(i32(min(x, sizes.width - 1u)), i32(min(y, sizes.height - 1u)));
  return clamp(textureLoad(picture, at, 0).rgb, vec3<f32>(0.0), vec3<f32>(1.0));
}

// A code in 0..1023, in the top 10 bits of a 16-bit sample
fn sample(code: f32) -> u32 {
  return u32(clamp(round(code), 0.0, 1023.0)) << 6u;
}

@compute @workgroup_size(computeWorkgroupSize)
fn main(@builtin(global_invocation_id) globalId: vec3<u32>) {
  if (!computeElementInRange(globalId)) {
    return;
  }
  let index = computeElementIndex(globalId);
  let lumaWords = sizes.width * sizes.height / 2u;
  if (index < lumaWords) {
    let first = index * 2u;
    let a = dot(colorAt(first % sizes.width, first / sizes.width), lumaWeights);
    let b = dot(colorAt((first + 1u) % sizes.width, (first + 1u) / sizes.width), lumaWeights);
    packed[index] = sample(64.0 + 876.0 * a) | (sample(64.0 + 876.0 * b) << 16u);
    return;
  }
  let pair = index - lumaWords;
  if (pair >= sizes.chromaWidth * sizes.chromaHeight) {
    return;
  }
  let cx = pair % sizes.chromaWidth;
  let cy = pair / sizes.chromaWidth;
  var sum = vec3<f32>(0.0);
  var count = 0.0;
  for (var dy = 0u; dy < sizes.rows; dy = dy + 1u) {
    for (var dx = 0u; dx < 2u; dx = dx + 1u) {
      sum = sum + colorAt(cx * 2u + dx, cy * sizes.rows + dy);
      count = count + 1.0;
    }
  }
  let color = sum / count;
  let luma = dot(color, lumaWeights);
  let cb = (color.b - luma) / 1.8556;
  let cr = (color.r - luma) / 1.5748;
  packed[index] = sample(512.0 + 896.0 * cb) | (sample(512.0 + 896.0 * cr) << 16u);
}
