// SPDX-License-Identifier: GPL-3.0-or-later

// 只实现 fillValues 读写的节点接口。textContent 赋值与浏览器一样会替换子节点。
export function makeValueNode() {
    return {
        ownerDocument: {
            createTextNode: (data) => ({
                nodeType: 3,
                data,
                textContent: data,
            }),
            createElement: (tag) => ({
                nodeType: 1,
                tagName: tag.toUpperCase(),
            }),
        },
        childNodes: [],
        replacements: 0,
        replaceChildren(...children) {
            this.replacements++;
            this.childNodes = children;
        },
        get textContent() {
            return this.childNodes.map((child) => child.textContent).join("");
        },
        set textContent(text) {
            this.childNodes = text
                ? [this.ownerDocument.createTextNode(text)]
                : [];
        },
    };
}
