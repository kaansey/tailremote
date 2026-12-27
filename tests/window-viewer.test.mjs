import test from 'node:test';
import assert from 'node:assert/strict';
import { windowSelection } from '../web/window-viewer.js';

test('window picker requires an explicit view-only capability and known selection method', () => {
  for (const host of [null, {}, {windowCapture:true},
    {windowCapture:{supported:true,selection:'list'}},
    {windowCapture:{supported:false,viewOnly:true,selection:'list'}},
    {windowCapture:{supported:true,viewOnly:true,selection:'app'}},
    {windowCapture:{supported:1,viewOnly:true,selection:'list'}}]) {
    assert.equal(windowSelection(host), null);
  }
  for (const selection of ['list','host-picker']) {
    assert.equal(windowSelection({windowCapture:{supported:true,viewOnly:true,selection}}), selection);
  }
});
