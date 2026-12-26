const native = require('./lib/native');
const composite = require('./lib/composite');
const dex = require('./lib/dex');

module.exports = Object.assign({}, native, { composite, dex });
