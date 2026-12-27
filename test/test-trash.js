/**
 * 回收站 / 废纸篓原生接口测试。
 * 默认仅执行纯只读校验（isSupported + query），绝不调用任何破坏性 empty 接口；
 * 仅在显式传入 `--empty` 参数时才执行 empty() 及参数校验。
 */
const assert = require('assert');
const { TrashManager } = require('../index');

/**
 * 验证原生回收站接口及 macOS 后台查询的稳定性。
 * @returns {Promise<void>} 所有选定检查完成后结束。
 * @throws {Error} 原生调用或结果校验失败时抛出。
 */
async function main() {
  // 校验原生能力检测接口。
  const supported = TrashManager.isSupported();
  console.log('TrashManager.isSupported():', supported);
  assert.strictEqual(typeof supported, 'boolean', 'isSupported should return boolean');

  // 校验只读查询接口返回字段类型与结构。
  const info = await TrashManager.query();
  console.log('TrashManager.query():', info);

  assert.strictEqual(typeof info, 'object', 'query result should be an object');
  assert.strictEqual(typeof info.success, 'boolean', 'success should be boolean');
  assert.strictEqual(typeof info.itemCount, 'number', 'itemCount should be number');
  assert.strictEqual(typeof info.totalSize, 'number', 'totalSize should be number');

  if (process.platform === 'win32') {
    assert.strictEqual(supported, true, 'Windows should report isSupported() === true');
    assert.strictEqual(info.success, true, `Windows queryTrash should succeed: ${info.error}`);
    assert.ok(info.itemCount >= 0, 'itemCount should be >= 0');
    assert.ok(info.totalSize >= 0, 'totalSize should be >= 0');
  }

  if (process.platform === 'darwin') {
    assert.strictEqual(supported, true, 'macOS should load both Swift trash symbols');
    assert.strictEqual(info.success, true, `Finder query failed: ${info.error}`);

    // Rosetta 下后台 NSAppleScript 曾在并发请求时超时 (-1712)，仅检查只读查询。
    const results = await Promise.all(Array.from({ length: 16 }, () => TrashManager.query()));
    for (const result of results) {
      assert.strictEqual(result.success, true, `Finder query failed: ${result.error}`);
      assert.ok(Number.isInteger(result.itemCount) && result.itemCount >= 0);
      assert.strictEqual(result.totalSize, -1);
    }
  }

  if (process.argv.includes('--empty')) {
    let rejectedInvalidArg = false;
    try {
      await TrashManager.empty('invalid');
    } catch (err) {
      rejectedInvalidArg = err instanceof TypeError;
    }
    assert.strictEqual(rejectedInvalidArg, true, 'empty() should throw TypeError on non-object options');

    const emptyResult = await TrashManager.empty({
      noConfirmation: true,
      noProgressUi: true,
      noSound: false
    });
    console.log('TrashManager.empty():', emptyResult);
    assert.strictEqual(emptyResult.success, true, `emptyTrash should succeed: ${emptyResult.error}`);
  }

  console.log('test-trash passed.');
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
