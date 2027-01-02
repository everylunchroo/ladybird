/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! The legend element, https://html.spec.whatwg.org/multipage/form-elements.html#the-legend-element

use super::form_controls::{refresh_disabled_state_of_descendant_form_controls, update_fill_of_descendant_sliders};
use super::form_owner::form_owner;
use super::presentational_hints::has_attribute;
use crate::dom::hooks::IsSubtreeRoot;
use crate::dom::node_class::NodeClassId;
use crate::dom::node_ref::NodeRef;
use crate::stage::MainThread;
use crate::stage::MayRunScript;
use crate::stage::TreeChange;

/// Whether `node` is a fieldset element whose disabled attribute is specified.
fn is_disabled_field_set(main_thread: &MainThread<'_>, node: NodeRef) -> bool {
    node.class_id().is_a(NodeClassId::HTMLFieldSetElement)
        && node
            .read(main_thread)
            .as_element()
            .is_some_and(|field_set| has_attribute(field_set, ak::fly_string_raw!("disabled")))
}

/// Has the form controls in `node` refresh their disabled state, where it is a fieldset element whose disabled attribute
/// is specified, for which the first legend element child decides which of its descendants it disables.
/// https://html.spec.whatwg.org/multipage/form-elements.html#concept-fieldset-disabled
fn refresh_disabled_state_of_form_controls_under_disabled_field_set(
    main_thread: &mut MainThread<'_>,
    node: Option<NodeRef>,
) {
    if let Some(field_set) = node.filter(|&node| is_disabled_field_set(main_thread, node)) {
        refresh_disabled_state_of_descendant_form_controls(main_thread, field_set);
    }
}

/// Updates the fill of the sliders that the function above refreshed the disabled state of.
fn update_sliders_under_disabled_field_set(main_thread: &mut MayRunScript<'_>, node: NodeRef) {
    if is_disabled_field_set(main_thread, node) {
        update_fill_of_descendant_sliders(main_thread, node);
    }
}

/// https://html.spec.whatwg.org/multipage/form-elements.html#dom-legend-form
pub(crate) fn form(legend: NodeRef) -> Option<NodeRef> {
    // The form IDL attribute's behavior depends on whether the legend element is in a fieldset element or not. If the
    // legend has a fieldset element as its parent, then the form IDL attribute must return the same value as the form
    // IDL attribute on that fieldset element. Otherwise, it must return null.
    let field_set = legend
        .parent()
        .filter(|parent| parent.class_id().is_a(NodeClassId::HTMLFieldSetElement))?;
    form_owner(field_set)
}

/// The insertion steps of a legend element.
pub(crate) fn insertion_steps(main_thread: &mut MayRunScript<'_>, inserted_node: NodeRef) {
    refresh_disabled_state_of_form_controls_under_disabled_field_set(main_thread, inserted_node.parent());
    if let Some(parent) = inserted_node.parent() {
        update_sliders_under_disabled_field_set(main_thread, parent);
    }
}

/// The moving steps of a legend element.
pub(crate) fn moving_steps(
    tree: &mut TreeChange<'_, '_>,
    moved_node: NodeRef,
    is_subtree_root: IsSubtreeRoot,
    old_parent: NodeRef,
) {
    if is_subtree_root != IsSubtreeRoot::Yes {
        return;
    }
    refresh_disabled_state_of_form_controls_under_disabled_field_set(tree, Some(old_parent));
    tree.owe(update_sliders_under_disabled_field_set, old_parent);
    let parent = moved_node.parent();
    if parent != Some(old_parent) {
        refresh_disabled_state_of_form_controls_under_disabled_field_set(tree, parent);
        if let Some(parent) = parent {
            tree.owe(update_sliders_under_disabled_field_set, parent);
        }
    }
}
