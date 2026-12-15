//! This crate provides Python language support for the [tree-sitter] parsing library.
//!
//! Typically, you will use the [`LANGUAGE`] constant to add this language to a
//! tree-sitter [`Parser`], and then use the parser to parse some code:
//!
//! ```
//! let code = r#"
//!     def double(x):
//!         return x * 2
//! "#;
//! let mut parser = tree_sitter::Parser::new();
//! let language = tree_sitter_python::LANGUAGE;
//! parser
//!     .set_language(&language.into())
//!     .expect("Error loading Python parser");
//! let tree = parser.parse(code, None).unwrap();
//! assert!(!tree.root_node().has_error());
//! ```
//!
//! [`Parser`]: https://docs.rs/tree-sitter/0.25.8/tree_sitter/struct.Parser.html
//! [tree-sitter]: https://tree-sitter.github.io/

use tree_sitter_language::LanguageFn;

extern "C" {
    fn tree_sitter_python() -> *const ();
}

/// The tree-sitter [`LanguageFn`] for this grammar.
pub const LANGUAGE: LanguageFn = unsafe { LanguageFn::from_raw(tree_sitter_python) };

/// The content of the [`node-types.json`] file for this grammar.
///
/// [`node-types.json`]: https://tree-sitter.github.io/tree-sitter/using-parsers/6-static-node-types
pub const NODE_TYPES: &str = include_str!("../../src/node-types.json");

/// The syntax highlighting query for this language.
pub const HIGHLIGHTS_QUERY: &str = include_str!("../../queries/highlights.scm");

/// The symbol tagging query for this language.
pub const TAGS_QUERY: &str = include_str!("../../queries/tags.scm");

#[cfg(test)]
mod tests {
    #[test]
    fn test_can_load_grammar() {
        let mut parser = tree_sitter::Parser::new();
        parser
            .set_language(&super::LANGUAGE.into())
            .expect("Error loading Python parser");
    }

    /// Counts the characters the lexers step over, a deterministic proxy for
    /// parse time that shows when a scanner rereads the same input.
    fn lexed_characters(source: &str) -> usize {
        use std::sync::{
            atomic::{AtomicUsize, Ordering},
            Arc,
        };

        let count = Arc::new(AtomicUsize::new(0));
        let mut parser = tree_sitter::Parser::new();
        parser.set_language(&super::LANGUAGE.into()).unwrap();
        let counter = Arc::clone(&count);
        parser.set_logger(Some(Box::new(move |log_type, message| {
            if log_type == tree_sitter::LogType::Lex && message.contains(" character:") {
                counter.fetch_add(1, Ordering::Relaxed);
            }
        })));
        let tree = parser.parse(source, None).unwrap();
        assert!(!tree.root_node().has_error());
        count.load(Ordering::Relaxed)
    }

    fn assert_lexed_in_linear_time(source: &str) {
        let lexed = lexed_characters(source);
        assert!(
            lexed < 10 * source.len(),
            "lexed {lexed} characters for a {}-byte source",
            source.len()
        );
    }

    #[test]
    fn test_comment_lines_after_a_one_line_suite_are_lexed_in_linear_time() {
        assert_lexed_in_linear_time(&format!("def h(): pass\n{}", "# x\n".repeat(1000)));
    }

    #[test]
    fn test_comment_lines_indented_less_than_their_block_are_lexed_in_linear_time() {
        assert_lexed_in_linear_time(&format!(
            "def f():\n    x = 1\n{}    y = 2\n",
            "#    z = 3\n".repeat(1000)
        ));
    }

    #[test]
    fn test_a_method_missing_its_colon_keeps_the_next_method_in_its_class() {
        let source = "\
def good():
    return 1


class Box:
    def size(self)
        return 4

    def grow(self):
        return 3
";
        let mut parser = tree_sitter::Parser::new();
        parser.set_language(&super::LANGUAGE.into()).unwrap();
        let tree = parser.parse(source, None).unwrap();
        let name = |node: tree_sitter::Node| {
            node.child_by_field_name("name")
                .map(|name| &source[name.byte_range()])
        };

        let mut cursor = tree.walk();
        let mut grow = None;
        'walk: loop {
            let node = cursor.node();
            if node.kind() == "function_definition" && name(node) == Some("grow") {
                grow = Some(node);
                break;
            }
            if cursor.goto_first_child() {
                continue;
            }
            while !cursor.goto_next_sibling() {
                if !cursor.goto_parent() {
                    break 'walk;
                }
            }
        }
        let grow = grow.expect("no function named grow");
        let class = std::iter::successors(grow.parent(), |node| node.parent())
            .find(|node| node.kind() == "class_definition");
        assert_eq!(
            class.and_then(name),
            Some("Box"),
            "{}",
            tree.root_node().to_sexp()
        );
    }
}
